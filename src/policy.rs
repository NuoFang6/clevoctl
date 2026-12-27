use crate::Result;
use serde::{Deserialize, Serialize};
use std::collections::BTreeMap;

// tuxedo_io 4.25.1rc clamps nonzero Clevo fan writes to 25%, not TCC's 20%.
pub const MIN_DUTY: u8 = 25;
pub const MODES: [&str; 4] = ["quiet", "power_saving", "entertainment", "performance"];
#[derive(Clone, Copy, Serialize, Deserialize, PartialEq, Debug)]
#[serde(rename_all = "snake_case")]
pub enum Control {
    Auto,
    Slow,
    Silent,
    Full,
    MaxQ,
    Table,
    Max,
    Independent,
    Cross,
}

impl Control {
    pub fn matches_ec(self, raw: u16, requested: &str, actual: Option<&str>) -> bool {
        // CV15S returns D7=8 after releasing manual duty and selecting performance + auto.
        // The same value also occurs under software control, so it is not a standalone mode.
        self.ec_mode().is_some_and(|(_, expected)| raw == expected)
            || (self == Self::Auto
                && raw == 8
                && requested == "performance"
                && actual == Some("performance"))
    }
    pub fn ec_mode(self) -> Option<(&'static str, u16)> {
        match self {
            Self::Auto => Some(("auto", 2)),
            Self::Silent => Some(("silent", 8)),
            Self::Full => Some(("full", 16)),
            Self::Slow => Some(("slow", 64)),
            Self::Table => Some(("table", 4)),
            Self::MaxQ => Some(("max_q", 1)),
            _ => None,
        }
    }
}

pub fn assisted_duty(own: [u8; 2], gpu_temp: u8, package: u8, coupling: [u8; 2]) -> [u8; 2] {
    let cross = |duty: u8, weight: u8| {
        if duty == 0 || weight == 0 {
            0
        } else {
            ((u16::from(duty) * u16::from(weight)).div_ceil(100) as u8).max(MIN_DUTY)
        }
    };
    let cpu_from_gpu = if gpu_temp >= 80 {
        cross(own[1], coupling[0])
    } else {
        0
    };
    let gpu_from_cpu = if gpu_temp >= 80 && package >= 85 {
        cross(own[0], coupling[1])
    } else {
        0
    };
    [own[0].max(cpu_from_gpu), own[1].max(gpu_from_cpu)]
}

// Fixed 20..100 °C knots make edits independent of the UI and easy to validate.
#[derive(Clone, Serialize, Deserialize, PartialEq)]
#[serde(deny_unknown_fields)]
pub struct Preset {
    pub mode: String,
    pub fan: Control,
    pub cpu: [u8; 9],
    pub gpu: [u8; 9],
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub ec_curve: Option<[[u8; 4]; 2]>,
    pub coupling: [u8; 2],
    pub delay: u8,
}
#[derive(Clone, Serialize, Deserialize, PartialEq)]
#[serde(deny_unknown_fields)]
pub struct Config {
    pub ac: String,
    pub battery: String,
    pub profiles: BTreeMap<String, Preset>,
}
impl Default for Config {
    fn default() -> Self {
        let mut profiles = BTreeMap::new();
        for name in MODES {
            profiles.insert(
                name.into(),
                Preset {
                    mode: name.into(),
                    fan: Control::Auto,
                    cpu: [0, 0, 0, 25, 32, 40, 55, 80, 100],
                    gpu: [0, 0, 0, 25, 35, 50, 75, 100, 100],
                    ec_curve: None,
                    coupling: [85, 35],
                    delay: 8,
                },
            );
        }
        profiles.insert(
            "GPU 热负载 · 静音互助".into(),
            Preset {
                mode: "performance".into(),
                fan: Control::Cross,
                cpu: [25, 25, 30, 40, 50, 65, 80, 95, 100],
                gpu: [25, 25, 25, 30, 40, 55, 70, 85, 100],
                ec_curve: None,
                coupling: [85, 35],
                delay: 8,
            },
        );
        profiles.insert(
            "双载 · 均衡".into(),
            Preset {
                mode: "performance".into(),
                fan: Control::Cross,
                cpu: [25, 25, 30, 40, 55, 70, 85, 100, 100],
                gpu: [25, 25, 30, 40, 55, 70, 85, 100, 100],
                ec_curve: None,
                coupling: [85, 35],
                delay: 8,
            },
        );
        profiles.insert(
            "双载 · 满速".into(),
            Preset {
                mode: "performance".into(),
                fan: Control::Max,
                cpu: [25, 25, 30, 40, 55, 70, 85, 100, 100],
                gpu: [25, 25, 30, 40, 55, 70, 85, 100, 100],
                ec_curve: None,
                coupling: [85, 35],
                delay: 8,
            },
        );
        profiles.insert(
            "安静 · 双扇≤48%".into(),
            Preset {
                mode: "performance".into(),
                fan: Control::Independent,
                cpu: [25, 25, 25, 25, 30, 35, 42, 48, 48],
                gpu: [25, 25, 25, 25, 30, 35, 40, 42, 42],
                ec_curve: None,
                coupling: [85, 35],
                delay: 8,
            },
        );
        Self {
            ac: "performance".into(),
            battery: "power_saving".into(),
            profiles,
        }
    }
}
impl Config {
    pub fn decode(mut v: serde_json::Value) -> Result<Self> {
        if let Some(profiles) = v["profiles"].as_object_mut() {
            for p in profiles.values_mut().filter_map(|p| p.as_object_mut()) {
                // The old 40 °C value was also used at every lower temperature.
                for key in ["cpu", "gpu"] {
                    if let Some(row) = p.get_mut(key).and_then(|v| v.as_array_mut())
                        && row.len() == 7
                    {
                        let first = row[0].clone();
                        row.splice(0..0, [first.clone(), first]);
                    }
                }
                if p.get("fan").and_then(|f| f.as_str()) == Some("cross")
                    && p.get("coupling") == Some(&serde_json::json!([65, 45]))
                {
                    p.insert("coupling".into(), serde_json::json!([85, 35]));
                }
                p.remove("watts");
                p.remove("offsets");
                if p.get("fan")
                    .and_then(|f| f.as_str())
                    .is_some_and(|f| matches!(f, "silent" | "max_q"))
                {
                    p.insert("fan".into(), "auto".into());
                }
            }
        }
        let c: Self = serde_json::from_value(v)?;
        c.validate()?;
        Ok(c)
    }

    pub fn validate(&self) -> Result<()> {
        if !self.profiles.contains_key(&self.ac)
            || !self.profiles.contains_key(&self.battery)
            || self.profiles.len() > 24
            || MODES.iter().any(|m| !self.profiles.contains_key(*m))
        {
            return Err("需要四个基础方案和有效电源绑定，最多 24 项".into());
        }
        for (name, p) in &self.profiles {
            if name.trim().is_empty()
                || name.len() > 72
                || name.chars().any(char::is_control)
                || !MODES.contains(&p.mode.as_str())
                || (MODES.contains(&name.as_str()) && name != &p.mode)
            {
                return Err("方案名称或固件档位无效".into());
            }
            if p.fan == Control::Slow && p.mode != "entertainment" {
                return Err("原厂慢风扇仅限娱乐档".into());
            }
            if p.coupling.iter().any(|v| *v > 100) || p.delay > 60 {
                return Err("联动系数或延迟越界".into());
            }
            if let Some(rows) = p.ec_curve {
                for ([t2, d2, t3, d3], end) in rows.into_iter().zip([100, 99]) {
                    if !(40 < t2 && t2 < t3 && t3 < end && 25 < d2 && d2 < d3 && d3 < 100) {
                        return Err("EC 中间节点必须在端点内，温度和占空比严格递增".into());
                    }
                }
            }
            for curve in [p.cpu, p.gpu] {
                if !curve.is_sorted()
                    || curve[6] == 0
                    || curve
                        .iter()
                        .any(|&d| d != 0 && !(MIN_DUTY..=100).contains(&d))
                {
                    return Err("曲线仅允许 0% 或 25–100%，不能下降，80°C 起不能停转".into());
                }
            }
        }
        Ok(())
    }
    pub fn bound(&self, ac: bool) -> String {
        if ac {
            self.ac.clone()
        } else {
            self.battery.clone()
        }
    }
}
fn curve(points: [u8; 9], temp: u8) -> u8 {
    let offset = usize::from(temp.clamp(20, 100) - 20);
    let i = (offset / 10).min(7);
    let t = offset - i * 10;
    if points[i] == 0 && t > 0 && points[i + 1] > 0 {
        // No intermediate duty exists between stop and the minimum running speed.
        return MIN_DUTY
            + ((usize::from(points[i + 1] - MIN_DUTY) * t.saturating_sub(5) + 2) / 5) as u8;
    }
    ((points[i] as usize * (10 - t) + points[i + 1] as usize * t + 5) / 10) as u8
}
#[derive(Clone, Copy, Debug, Serialize, Deserialize, PartialEq, Eq, Default)]
#[serde(deny_unknown_fields)]
pub struct Offsets {
    pub enabled: bool,
    pub core: u16,
    pub memory: u16,
}
impl Offsets {
    pub fn valid(self) -> bool {
        matches!(self.core, 0 | 100 | 200)
            && matches!(self.memory, 0 | 100 | 200 | 300)
            && (!self.enabled || self.core + self.memory > 0)
    }
}
fn limited(points: [u8; 9], temp: u8) -> u8 {
    curve(points, temp).max(match temp {
        90.. => 40,
        80.. => 30,
        _ => 0,
    })
}
impl Preset {
    pub fn same_control(&self, other: &Self) -> bool {
        if self.mode != other.mode || self.fan != other.fan {
            return false;
        }
        match self.fan {
            Control::Table => {
                let defaults = [[60, 40, 80, 80]; 2];
                self.ec_curve.unwrap_or(defaults) == other.ec_curve.unwrap_or(defaults)
            }
            Control::Independent | Control::Cross => {
                self.cpu == other.cpu
                    && self.gpu == other.gpu
                    && self.delay == other.delay
                    && (self.fan != Control::Cross || self.coupling == other.coupling)
            }
            _ => true,
        }
    }

    pub fn target(&self, temps: [u8; 2], package: u8) -> Result<Option<[u8; 2]>> {
        self.target_running(temps, package, [true; 2])
    }
    pub fn target_running(
        &self,
        [cpu, gpu]: [u8; 2],
        package: u8,
        running: [bool; 2],
    ) -> Result<Option<[u8; 2]>> {
        if self.fan.ec_mode().is_some() {
            return Ok(None);
        }
        if ![cpu, gpu, package].iter().all(|v| (2..=115).contains(v)) {
            return Err("温度读数无效，交回固件".into());
        }
        if self.fan == Control::Max {
            return Ok(Some([100; 2]));
        }
        let demand = |points: [u8; 9], temp: u8, on: bool| {
            if !on
                && temp < 80
                && points
                    .iter()
                    .rposition(|&d| d == 0)
                    .is_some_and(|i| usize::from(temp) < 25 + i * 10)
            {
                0
            } else {
                limited(points, temp)
            }
        };
        let (a, b) = (
            demand(self.cpu, cpu, running[0]),
            demand(self.gpu, gpu, running[1]),
        );
        Ok(Some(match self.fan {
            Control::Cross => assisted_duty([a, b], gpu, package, self.coupling),
            _ => [a, b],
        }))
    }
}
#[derive(Default)]
pub struct Ramp {
    last: [u8; 2],
    fall_since: [Option<u64>; 2],
    cold_since: [Option<u64>; 2],
}
impl Ramp {
    pub fn from_channels(raw: [[u8; 4]; 3]) -> Self {
        Self {
            last: [0, 1].map(|i| if raw[i][0] == 0 { 0 } else { MIN_DUTY }),
            ..Self::default()
        }
    }
    pub fn running(&self) -> [bool; 2] {
        self.last.map(|v| v > 0)
    }
    pub fn step(&mut self, target: [u8; 2], now: u64, delay: u8) -> [u8; 2] {
        for (i, need) in target.into_iter().enumerate() {
            if need == 0 && self.last[i] > 0 {
                let since = *self.cold_since[i].get_or_insert(now);
                if now.saturating_sub(since) >= u64::from(delay.max(10)) && self.last[i] <= MIN_DUTY
                {
                    self.last[i] = 0;
                    self.fall_since[i] = None;
                    continue;
                }
            } else {
                self.cold_since[i] = None;
            }
            let need = if need == 0 && self.last[i] > 0 {
                MIN_DUTY
            } else {
                need
            };
            if need >= self.last[i] {
                self.last[i] = need;
                self.fall_since[i] = None;
            } else if now.saturating_sub(*self.fall_since[i].get_or_insert(now)) >= u64::from(delay)
            {
                self.last[i] = need.max(self.last[i].saturating_sub(4));
            }
        }
        self.last
    }
}
#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn measured_assistance_is_directional_and_temperature_gated() {
        let weights = [85, 35];
        assert_eq!(assisted_duty([40, 30], 79, 95, weights), [40, 30]);
        assert_eq!(assisted_duty([25, 80], 80, 70, weights), [68, 80]);
        assert_eq!(assisted_duty([100, 30], 80, 84, weights), [100, 30]);
        assert_eq!(assisted_duty([100, 30], 80, 85, weights), [100, 35]);
        assert_eq!(assisted_duty([0, 80], 80, 90, weights), [68, 80]);
    }

    #[test]
    fn legacy_cross_default_migrates_to_measured_weights() {
        let mut v = serde_json::json!(Config::default());
        v["profiles"]["GPU 热负载 · 静音互助"]["coupling"] = serde_json::json!([65, 45]);
        v["profiles"]["GPU 热负载 · 静音互助"]["fan"] = serde_json::json!("cross");
        let c = Config::decode(v).unwrap();
        assert_eq!(c.profiles["GPU 热负载 · 静音互助"].coupling, [85, 35]);
    }

    #[test]
    fn recommendations_validate_and_use_measured_assist() {
        let c = Config::default();
        c.validate().unwrap();
        for name in [
            "GPU 热负载 · 静音互助",
            "双载 · 均衡",
            "双载 · 满速",
            "安静 · 双扇≤48%",
        ] {
            assert!(c.profiles.contains_key(name));
        }
        assert_eq!(c.profiles["双载 · 满速"].fan, Control::Max);
        assert_eq!(c.profiles["双载 · 均衡"].coupling, [85, 35]);
        let quiet = &c.profiles["安静 · 双扇≤48%"];
        assert_eq!(quiet.fan, Control::Independent);
        assert_eq!(quiet.cpu.iter().copied().max(), Some(48));
        assert_eq!(quiet.gpu.iter().copied().max(), Some(42));
    }

    #[test]
    fn tcc_floor_per_channel() {
        let mut p = Config::default().profiles["quiet"].clone();
        p.fan = Control::Independent;
        p.cpu = [25; 9];
        p.gpu = p.cpu;
        for (t, d) in [(79, 25), (80, 30), (89, 30), (90, 40), (105, 40)] {
            assert_eq!(p.target([t, 50], 100).unwrap(), Some([d, 25]));
            assert_eq!(p.target([50, t], 50).unwrap(), Some([25, d]));
        }
        p.fan = Control::Cross;
        p.coupling = [80, 0];
        assert_eq!(p.target([50, 90], 50).unwrap(), Some([32, 40]));
    }
    #[test]
    fn device_offsets() {
        for core in [0, 100, 200] {
            for memory in [0, 100, 200, 300] {
                assert_eq!(
                    Offsets {
                        enabled: true,
                        core,
                        memory
                    }
                    .valid(),
                    core + memory > 0
                );
            }
        }
        for (core, memory) in [(50, 100), (200, 150), (300, 0), (0, 400)] {
            assert!(
                !Offsets {
                    enabled: true,
                    core,
                    memory
                }
                .valid()
            );
        }
    }
    #[test]
    fn ec_bounds_and_migration() {
        let mut c = Config::default();
        for (row, valid) in [
            ([60, 41, 80, 80], true),
            ([40, 40, 80, 80], false),
            ([60, 40, 99, 80], false),
            ([60, 80, 80, 80], false),
            ([80, 40, 60, 80], false),
        ] {
            c.profiles.get_mut("performance").unwrap().ec_curve = Some([row; 2]);
            assert_eq!(c.validate().is_ok(), valid);
        }
        let mut v = serde_json::json!(Config::default());
        v["profiles"]["quiet"]["offsets"] = serde_json::json!({"enabled":true,"core":200});
        v["profiles"]["quiet"]["watts"] = serde_json::json!([10, 20]);
        assert_eq!(
            serde_json::json!(Config::decode(v).unwrap()),
            serde_json::json!(Config::default())
        );
    }
    #[test]
    fn native_modes_never_emit_duty() {
        let mut c = Config::default();
        c.profiles.get_mut("quiet").unwrap().fan = Control::Slow;
        assert!(c.validate().is_err());
        for f in [
            Control::Auto,
            Control::Slow,
            Control::Table,
            Control::Full,
            Control::Silent,
            Control::MaxQ,
        ] {
            let mut p = c.profiles["entertainment"].clone();
            p.fan = f;
            assert_eq!(p.target([90, 90], 90).unwrap(), None);
        }
    }
    #[test]
    fn removed_sync_is_not_a_strategy() {
        assert!(serde_json::from_str::<Control>(r#""sync""#).is_err());
    }
    #[test]
    fn invalid_settings() {
        let mut c = Config::default();
        assert!(c.validate().is_ok());
        for core in [0, 100, 200] {
            for memory in [0, 100, 200, 300] {
                assert_eq!(
                    Offsets {
                        enabled: true,
                        core,
                        memory
                    }
                    .valid(),
                    core + memory > 0
                );
            }
        }
        for (core, memory) in [(50, 100), (200, 150), (300, 0), (0, 400)] {
            assert!(
                !Offsets {
                    enabled: true,
                    core,
                    memory
                }
                .valid()
            );
        }
        let mut p = c.profiles["quiet"].clone();
        p.cpu[4] = 5;
        c.profiles.insert("quiet".into(), p);
        assert!(c.validate().is_err());
    }
    #[test]
    fn modes_and_sensor_faults() {
        let mut p = Config::default().profiles["performance"].clone();
        assert_eq!(p.target([0, 0], 0).unwrap(), None);
        p.fan = Control::Independent;
        assert!(p.target([0, 20], 50).is_err());
        assert_eq!(p.target([60, 86], 65).unwrap(), Some([32, 90]));
        assert_eq!(p.target([60, 42], 95).unwrap(), Some([32, 25]));
        assert_eq!(p.target([65, 40], 70).unwrap(), Some([36, 0]));
        p.fan = Control::Cross;
        assert_eq!(p.target([90, 40], 72).unwrap(), Some([80, 0]));
    }
    #[test]
    fn existing_quiet_curve_is_preserved() {
        let mut p = Config::default().profiles["performance"].clone();
        p.cpu = [25, 25, 25, 25, 31, 32, 45, 45, 51];
        p.gpu = p.cpu;
        for mode in [Control::Independent, Control::Cross] {
            p.fan = mode;
            assert_eq!(p.target([90, 86], 99).unwrap(), Some([45, 45]));
            assert_eq!(p.target([100, 110], 100).unwrap(), Some([51, 51]));
            assert!(p.target([90, 50], 0).is_err());
        }
    }
    #[test]
    fn stop_hysteresis_and_assist() {
        let mut p = Config::default().profiles["quiet"].clone();
        p.fan = Control::Independent;
        let mut r = Ramp::from_channels([[64; 4]; 3]);
        for (now, temp, expected) in [
            (0, 40, 25),
            (9, 40, 25),
            (10, 41, 25),
            (11, 40, 25),
            (20, 40, 25),
            (21, 40, 0),
            (22, 44, 0),
            (23, 40, 0),
            (24, 45, 25),
            (25, 40, 25),
        ] {
            let target = p
                .target_running([temp, 50], 50, r.running())
                .unwrap()
                .unwrap();
            assert_eq!(r.step(target, now, 0), [expected, 25]);
        }
        p.fan = Control::Cross;
        assert_eq!(
            p.target_running([35, 50], 52, [false, true]).unwrap(),
            Some([0, 25])
        );
        assert_eq!(
            p.target_running([44, 44], 52, [false; 2]).unwrap(),
            Some([0, 0])
        );
        let mut r = Ramp::default();
        r.step([100, 25], 0, 0);
        for t in 1..30 {
            assert!(r.step([0, 0], t, 0).iter().all(|d| *d == 0 || *d >= 25));
        }
    }
    #[test]
    fn migrate_seven_points_without_enabling_stop() {
        let c =
            Config::decode(serde_json::from_str(include_str!("../profiles/cv15s.json")).unwrap())
                .unwrap();
        assert_eq!(
            c.profiles["静音 满功耗"].cpu,
            [25, 25, 25, 25, 31, 32, 45, 45, 51]
        );
    }
    #[test]
    fn ramp() {
        let mut r = Ramp::default();
        assert_eq!(r.step([80, 45], 0, 4), [80, 45]);
        assert_eq!(r.step([35, 50], 1, 4), [80, 50]);
        assert_eq!(r.step([35, 50], 5, 4), [76, 50]);
        assert_eq!(r.step([100, 100], 6, 4), [100, 100]);
    }
    #[test]
    fn exhaust_temperatures() {
        let mut p = Config::default().profiles["performance"].clone();
        for mode in [Control::Independent, Control::Cross, Control::Max] {
            p.fan = mode;
            for a in 2..=115 {
                for b in 2..=115 {
                    let d = p.target([a, b], a).unwrap().unwrap();
                    assert!(d.iter().all(|v| *v == 0 || (MIN_DUTY..=100).contains(v)));
                    if mode == Control::Max {
                        assert_eq!(d, [100; 2]);
                    } else if mode == Control::Independent {
                        assert_eq!(d, [curve(p.cpu, a), curve(p.gpu, b)]);
                    }
                }
            }
        }
    }
}
