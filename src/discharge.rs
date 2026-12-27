use serde::{Deserialize, Serialize};
use std::collections::VecDeque;

pub const TARGET: &str = "power_saving";
pub const LOCKED: &str = "电池压降保护已锁定省电档，请接通电源后再切换";

#[derive(Clone, Copy, Debug, Default, PartialEq, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum Protection {
    Off,
    #[default]
    Armed,
    Low,
    Drop,
    Near,
}

impl Protection {
    pub fn locked(self) -> bool {
        !matches!(self, Self::Off | Self::Armed)
    }

    pub fn on_power(self, ac: bool) -> Self {
        if ac && self.locked() {
            Self::Armed
        } else {
            self
        }
    }
}

pub fn voltage(data: &str) -> Option<f64> {
    let mut present = false;
    let mut discharging = false;
    let mut uv = None;
    for line in data.lines() {
        match line {
            "POWER_SUPPLY_PRESENT=1" => present = true,
            "POWER_SUPPLY_STATUS=Discharging" => discharging = true,
            _ => {
                if let Some(value) = line.strip_prefix("POWER_SUPPLY_VOLTAGE_NOW=") {
                    uv = value.parse::<u32>().ok();
                }
            }
        }
    }
    uv.filter(|v| present && discharging && (9_000_000..=18_000_000).contains(v))
        .map(|v| f64::from(v) / 1e6)
}

pub fn load(data: &str, volts: Option<f64>) -> Option<f64> {
    let v = volts?;
    let current = data
        .lines()
        .find_map(|line| line.strip_prefix("POWER_SUPPLY_CURRENT_NOW="))?
        .parse::<i32>()
        .ok()?
        .unsigned_abs();
    let watts = v * f64::from(current) / 1e6;
    (watts > 0. && watts <= 250.).then_some(watts)
}

#[derive(Default)]
pub struct Trend(VecDeque<(f64, f64)>);

impl Trend {
    pub fn update(&mut self, now: f64, volts: Option<f64>) -> Option<Protection> {
        let Some(v) = volts else {
            self.0.clear();
            return None;
        };
        if v <= 14.0 {
            return Some(Protection::Low);
        }
        if self
            .0
            .back()
            .is_some_and(|&(t, _)| now <= t || now - t > 2.5)
        {
            self.0.clear();
        }
        self.0.push_back((now, v));
        while now - self.0[0].0 > 16.0 {
            self.0.pop_front();
        }
        if v >= 14.6 {
            return None;
        }
        if self
            .0
            .iter()
            .any(|&(t, old)| now - t <= 5.5 && old - v >= 0.5)
        {
            return Some(Protection::Drop);
        }
        let (start, first) = self.0[0];
        let n = self.0.len();
        if now - start < 10.0 || n < 4 || v >= self.0[n - 2].1 || self.0[n - 2].1 > self.0[n - 3].1
        {
            return None;
        }
        if now - start >= 14.0 && first - v >= 0.25 {
            return Some(Protection::Drop);
        }
        // Fit voltage against elapsed time, not sample index. Never extrapolate one step.
        let mean = self.0.iter().map(|(t, _)| t).sum::<f64>() / n as f64;
        let cov = self
            .0
            .iter()
            .map(|(t, x)| (t - mean) * (x - v))
            .sum::<f64>();
        let var = self.0.iter().map(|(t, _)| (t - mean).powi(2)).sum::<f64>();
        let fall = -cov / var;
        (fall >= 0.005 && v - 14.0 <= 30.0 * fall).then_some(Protection::Near)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn low_voltage_does_not_release_peak_limits() {
        let sample = "POWER_SUPPLY_CURRENT_NOW=-3000000";
        assert_eq!(load(sample, Some(15.)), Some(45.));
        assert_eq!(load(sample, Some(14.)), Some(42.));
        assert_eq!(
            load("POWER_SUPPLY_CURRENT_NOW=1000000", Some(14.5)),
            Some(14.5)
        );
        assert_eq!(load("", Some(15.)), None);
        assert_eq!(load(sample, None), None);
    }

    #[test]
    fn entertainment_trace_and_recovery() {
        let mut trend = Trend::default();
        assert_eq!(trend.update(0., Some(15.023)), None);
        let lock = trend.update(1., Some(14.459)).unwrap();
        assert_eq!(lock, Protection::Drop);
        let restored: Protection =
            serde_json::from_str(&serde_json::to_string(&lock).unwrap()).unwrap();
        assert!(restored.on_power(false).locked());
        assert_eq!(restored.on_power(true), Protection::Armed);
        assert_eq!(Protection::Off.on_power(true), Protection::Off);
    }

    #[test]
    fn invalid_samples_and_gaps_do_not_create_steps() {
        let mut trend = Trend::default();
        assert_eq!(trend.update(0., Some(15.4)), None);
        assert_eq!(trend.update(1., Some(14.67)), None);
        assert_eq!(trend.update(2., None), None);
        assert_eq!(trend.update(3., Some(14.1)), None);
        assert_eq!(trend.update(4., Some(15.2)), None);
        assert_eq!(trend.update(8., Some(14.3)), None);
        assert_eq!(trend.update(9., Some(14.0)), Some(Protection::Low));
    }

    #[test]
    fn approaching_line_and_sustained_fall() {
        for (start, step, reason) in [
            (14.35, 0.01, Protection::Near),
            (14.87, 0.02, Protection::Drop),
        ] {
            let mut trend = Trend::default();
            assert_eq!(
                (0..=16).find_map(|i| trend.update(i as f64, Some(start - i as f64 * step))),
                Some(reason)
            );
        }
    }

    #[test]
    fn require_live_discharging_pack() {
        let row = "POWER_SUPPLY_PRESENT=1\nPOWER_SUPPLY_STATUS=Discharging\nPOWER_SUPPLY_VOLTAGE_NOW=13900000";
        assert_eq!(voltage(row), Some(13.9));
        assert_eq!(voltage(&row.replace("Discharging", "Charging")), None);
        assert_eq!(voltage(&row.replace("PRESENT=1", "PRESENT=0")), None);
        assert_eq!(voltage(&row.replace("13900000", "0")), None);
    }
}
