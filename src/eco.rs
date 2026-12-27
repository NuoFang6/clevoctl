//! Optional low-battery peak shaving. Never change the gauge or protection thresholds.
use crate::{Result, devices};
use std::{
    fs,
    path::{Path, PathBuf},
    time::Duration,
};

const OWNED: &str = "/run/clevoctl/low-battery-limits";
const PSTATE: &str = "/sys/devices/system/cpu/intel_pstate";
const DRM: &str = "/sys/bus/pci/devices/0000:00:02.0/drm";
const RESERVE: &str = "/var/lib/upower/cv15s-reserve-v1";

// The patched UPower updates this on each displayed point and power transition.
// Only use it for optional savings, never to decide whether a shutdown is safe.
fn low() -> Option<bool> {
    let age = fs::metadata(RESERVE)
        .ok()?
        .modified()
        .ok()?
        .elapsed()
        .ok()?;
    if age > Duration::from_secs(300) {
        return None;
    }
    let data = fs::read_to_string(RESERVE).ok()?;
    in_band(&data)
}

fn in_band(data: &str) -> Option<bool> {
    let mut fields = data.split_whitespace();
    let pct = fields.next()?.parse::<u32>().ok()?;
    let energy = fields.next()?.parse::<u32>().ok()?;
    Some(pct <= energy && energy <= 1_000_000 && pct / 10000 <= 25)
}

struct Limit(PathBuf, u32, u32);

impl Limit {
    fn read(&self) -> Result<u32> {
        Ok(fs::read_to_string(&self.0)?.trim().parse()?)
    }
    fn write(&self, value: u32) -> Result<()> {
        fs::write(&self.0, value.to_string())?;
        if self.read()? != value {
            return Err(format!("限频回读不符：{}", self.0.display()).into());
        }
        Ok(())
    }
}

fn cpu_limit() -> Limit {
    // Percentages reference the turbo maximum even with no_turbo=1.
    Limit(Path::new(PSTATE).join("max_perf_pct"), 100, 42)
}

fn limits() -> Result<[Limit; 3]> {
    // DRM card numbers can change across boots. Never probe the discrete GPU.
    let gt = fs::read_dir(DRM)?
        .flatten()
        .map(|d| d.path().join("gt/gt0"))
        .find(|p| p.is_dir())
        .ok_or("找不到 Intel GT0")?;
    Ok([
        cpu_limit(),
        Limit(gt.join("rps_boost_freq_mhz"), 1400, 1050),
        Limit(gt.join("rps_max_freq_mhz"), 1400, 1050),
    ])
}

fn claim(knobs: &[Limit], marker: &Path) -> Result<bool> {
    for knob in knobs {
        if knob.read()? != knob.1 {
            return Ok(false);
        }
    }
    fs::write(marker, "1")?;
    for knob in knobs {
        knob.write(knob.2)?;
    }
    Ok(true)
}

fn release(knobs: &[Limit]) -> Result<()> {
    let mut result = Ok(());
    for knob in knobs.iter().rev() {
        // Leave limits changed by another controller intact. Attempt every
        // restoration even if a different device has disappeared.
        if let Err(e) = knob.read().and_then(|v| {
            if v == knob.2 {
                knob.write(knob.1)
            } else {
                Ok(())
            }
        }) {
            result = Err(e);
        }
    }
    result
}

pub fn recover() -> Result<()> {
    if !Path::new(OWNED).try_exists()? {
        return Ok(());
    }
    match limits() {
        Ok(knobs) => release(&knobs)?,
        Err(e) => {
            release(&[cpu_limit()])?;
            return Err(e);
        }
    }
    fs::remove_file(OWNED)?;
    Ok(())
}

#[derive(Default)]
pub struct Limiter {
    pub active: bool,
    streak: u8,
    overridden: bool,
}

impl Limiter {
    fn wanted(&mut self, watts: Option<f64>, low: impl FnOnce() -> bool) -> bool {
        let Some(w) = watts else {
            self.streak = 0;
            return false;
        };
        let change = if self.active { w <= 23.0 } else { w >= 30.0 };
        self.streak = if change {
            self.streak.saturating_add(1)
        } else {
            0
        };
        if self.active {
            return self.streak < 10 && low();
        }
        if self.streak < 5 {
            return false;
        }
        self.streak = 0;
        low()
    }

    pub fn update(&mut self, ac: bool, watts: Option<f64>) {
        if ac {
            self.overridden = false;
        }
        let eligible = !ac && !self.overridden;
        let wanted = self.wanted(if eligible { watts } else { None }, || low() == Some(true));
        if let Err(e) = self.apply(wanted) {
            if !self.overridden {
                eprintln!("低电限频：{e}");
            }
            self.overridden = true;
            self.active = Path::new(OWNED).exists();
            if self.active && recover().is_ok() {
                self.active = false;
            }
        }
    }

    fn apply(&mut self, wanted: bool) -> Result<()> {
        if self.active && wanted {
            for knob in limits()? {
                if knob.read()? != knob.2 {
                    self.overridden = true;
                    break;
                }
            }
            if !self.overridden {
                return Ok(());
            }
        }
        if self.active {
            recover()?;
            self.active = false;
            self.streak = 0;
        } else if wanted {
            let cpu = Path::new(PSTATE);
            if fs::read_to_string(cpu.join("no_turbo"))?.trim() != "1"
                || fs::read_to_string(cpu.join("min_perf_pct"))?
                    .trim()
                    .parse::<u32>()?
                    > 42
                || devices::ac()?
            {
                return Ok(());
            }
            self.active = claim(&limits()?, Path::new(OWNED))?;
            self.overridden = !self.active;
        }
        Ok(())
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn keep_limits_through_critical() {
        for (pct, expected) in [(0, true), (80000, true), (259999, true), (260000, false)] {
            assert_eq!(in_band(&format!("{pct} 500000")), Some(expected));
        }
        assert_eq!(in_band("100000 90000"), Some(false));
        assert_eq!(in_band("bad"), None);
    }

    #[test]
    fn sustained_load_only_and_immediate_exit() {
        let mut l = Limiter::default();
        for _ in 0..4 {
            assert!(!l.wanted(Some(38.), || panic!()));
        }
        assert!(!l.wanted(Some(15.), || panic!()));
        for _ in 0..4 {
            assert!(!l.wanted(Some(38.), || panic!()));
        }
        assert!(l.wanted(Some(38.), || true));
        l.active = true;
        for _ in 0..9 {
            assert!(l.wanted(Some(21.), || true));
        }
        assert!(!l.wanted(Some(21.), || true));
        assert!(l.wanted(Some(28.), || true));
        assert!(!l.wanted(Some(40.), || false));
        assert!(!l.wanted(None, || panic!()));
    }

    #[test]
    fn release_preserves_external_changes() -> Result<()> {
        let dir = std::env::temp_dir().join(format!("clevo-eco-{}", std::process::id()));
        fs::create_dir(&dir)?;
        let knobs = [
            Limit(dir.join("cpu"), 100, 42),
            Limit(dir.join("gt"), 1400, 1050),
        ];
        let marker = dir.join("owned");
        for knob in &knobs {
            knob.write(knob.1)?;
        }
        assert!(claim(&knobs, &marker)?);
        assert_eq!(knobs[0].read()?, 42);
        knobs[1].write(900)?;
        release(&knobs)?;
        assert_eq!(knobs[0].read()?, 100);
        assert_eq!(knobs[1].read()?, 900);
        assert!(!claim(&knobs, &marker)?);
        assert_eq!(knobs[0].read()?, 100);
        fs::remove_dir_all(dir)?;
        Ok(())
    }
}
