use crate::{Result, policy::Offsets};
use serde_json::Value;
use std::{
    fs,
    path::Path,
    process::Command,
    sync::{
        Arc,
        atomic::{AtomicBool, Ordering},
    },
    thread::{self, JoinHandle},
};

const JOURNAL: &str = "/var/lib/clevoctl/owned-offsets.json";
const POWER: &str = "/sys/bus/pci/devices/0000:01:00.0/power/runtime_status";
const ZERO: [i32; 2] = [0; 2];

fn invoke(args: &[String]) -> Result<[i32; 2]> {
    let output = Command::new("/usr/bin/timeout")
        .args(["-k", "1", "3", "/usr/local/libexec/clevo-offset"])
        .args(args)
        .output()?;
    if !output.status.success() {
        return Err(format!(
            "NVML {} {}",
            output.status,
            String::from_utf8_lossy(&output.stderr).trim()
        )
        .into());
    }
    let v: Value = serde_json::from_slice(&output.stdout)?;
    Ok([
        serde_json::from_value(v["core"].clone())?,
        serde_json::from_value(v["memory"].clone())?,
    ])
}
fn record(pair: [i32; 2]) -> Result<()> {
    let tmp = format!("{JOURNAL}.new");
    fs::write(&tmp, serde_json::to_vec(&pair)?)?;
    fs::rename(tmp, JOURNAL)?;
    Ok(())
}
// Only claim a zero baseline. Never clear an unrelated offset, even on partial failure.
fn release(now: [i32; 2], owned: [i32; 2]) -> [bool; 2] {
    [0, 1].map(|i| owned[i] != 0 && now[i] == owned[i])
}
pub fn recover() -> Result<()> {
    if !Path::new(JOURNAL).try_exists()? {
        return Ok(());
    }
    let owned: [i32; 2] = serde_json::from_slice(&fs::read(JOURNAL)?)?;
    let now = invoke(&[])?;
    let mut failure = None;
    for (i, clear) in release(now, owned).into_iter().enumerate() {
        if clear && let Err(e) = set(i, owned[i], 0) {
            failure = Some(e);
        }
    }
    if let Some(e) = failure {
        return Err(e);
    }
    fs::remove_file(JOURNAL)?;
    Ok(())
}
fn set(i: usize, old: i32, new: i32) -> Result<[i32; 2]> {
    invoke(&[
        ["core", "memory"][i].into(),
        old.to_string(),
        new.to_string(),
    ])
}
fn apply_pair(
    pair: [i32; 2],
    cancel: &AtomicBool,
    mut journal: impl FnMut([i32; 2]) -> Result<()>,
    mut write: impl FnMut(usize, i32, i32) -> Result<[i32; 2]>,
) -> Result<()> {
    let mut owned = ZERO;
    for i in 0..2 {
        if pair[i] == 0 {
            continue;
        }
        if cancel.load(Ordering::Acquire) {
            return Err("方案已切换".into());
        }
        owned[i] = pair[i];
        journal(owned)?;
        if write(i, 0, pair[i])? != owned {
            return Err("偏移发生变化，已中断".into());
        }
    }
    if cancel.load(Ordering::Acquire) {
        return Err("方案已切换".into());
    }
    Ok(())
}
fn reconcile(pair: [i32; 2], cancel: &AtomicBool) -> Result<String> {
    recover()?;
    if pair == ZERO {
        return Ok("未启用".into());
    }
    if invoke(&[])? != ZERO {
        return Err("已有外部偏移，未接管".into());
    }
    apply_pair(pair, cancel, record, set)?;
    Ok(format!(
        "上次回读：核心 +{} / 显存 +{} MHz",
        pair[0], pair[1]
    ))
}
#[derive(Default)]
pub struct Manager {
    pub temporary: Option<Offsets>,
    note: String,
    wanted: [i32; 2],
    last: Option<[i32; 2]>,
    job: Option<JoinHandle<String>>,
    asleep: bool,
    cancel: Arc<AtomicBool>,
}
impl Manager {
    pub fn transition(&mut self, ac: bool, mode: Option<&str>) {
        if !ac || mode != Some("performance") {
            self.select(false, None);
        }
    }

    pub fn select(&mut self, ac: bool, config: Option<Offsets>) {
        self.cancel.store(true, Ordering::Release);
        self.asleep = false;
        self.note = "等待核对偏移".into();
        self.wanted = target(ac, config);
        self.temporary = config.filter(|_| self.wanted != ZERO);
        self.last = None;
    }
    pub fn poll(&mut self) {
        if let Some(job) = &self.job {
            if !job.is_finished() {
                return;
            }
            self.note = self
                .job
                .take()
                .unwrap()
                .join()
                .unwrap_or_else(|_| "偏移线程异常".into());
        }
        if self.wanted != ZERO && !fs::read_to_string(POWER).is_ok_and(|s| s.trim() == "active") {
            self.asleep = true;
            return;
        }
        if self.asleep {
            self.asleep = false;
            self.last = None;
        }
        let wanted = self.wanted;
        if self.last == Some(wanted) {
            return;
        }
        self.last = Some(wanted);
        if wanted == ZERO && !Path::new(JOURNAL).exists() {
            self.note = "未启用".into();
            return;
        }
        self.note = "正在核对偏移…".into();
        self.cancel = Arc::default();
        let cancel = self.cancel.clone();
        self.job = Some(thread::spawn(move || match reconcile(wanted, &cancel) {
            Ok(msg) => msg,
            Err(e) => match recover() {
                Ok(()) => format!("未应用：{e}"),
                Err(r) => format!("{e}；撤销失败：{r}"),
            },
        }));
    }
    pub fn status(&self) -> &str {
        if self.asleep {
            "等待独显活动"
        } else {
            &self.note
        }
    }
}
fn target(ac: bool, o: Option<Offsets>) -> [i32; 2] {
    o.filter(|x| ac && x.enabled && x.valid())
        .map_or(ZERO, |x| [x.core.into(), x.memory.into()])
}
#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn partial_change_and_cancellation() {
        let cancel = AtomicBool::default();
        let mut journal = Vec::new();
        let mut live = ZERO;
        let result = apply_pair(
            [100, 200],
            &cancel,
            |pair| {
                journal.push(pair);
                Ok(())
            },
            |i, old, new| {
                assert_eq!(live[i], old);
                live[i] = new;
                cancel.store(true, Ordering::Release);
                Ok(live)
            },
        );
        assert!(result.is_err());
        assert_eq!(journal, vec![[100, 0]]);
        assert_eq!(release(live, journal[0]), [true, false]);
        cancel.store(false, Ordering::Release);
        live = ZERO;
        let result = apply_pair(
            [100, 200],
            &cancel,
            |pair| {
                journal.push(pair);
                Ok(())
            },
            |i, _, new| {
                if i == 1 {
                    return Err("写入失败".into());
                }
                live[i] = new;
                Ok(live)
            },
        );
        assert!(result.is_err());
        assert_eq!(release(live, *journal.last().unwrap()), [true, false]);
    }
    #[test]
    fn lifecycle() {
        let o = Some(Offsets {
            enabled: true,
            core: 100,
            memory: 200,
        });
        let mut m = Manager::default();
        m.select(true, o);
        assert_eq!(m.wanted, [100, 200]);
        m.transition(true, Some("performance"));
        assert_eq!(m.temporary, o);
        for (ac, mode) in [
            (true, Some("entertainment")),
            (false, Some("performance")),
            (true, None),
        ] {
            m.select(true, o);
            m.transition(ac, mode);
            assert_eq!(m.temporary, None);
            m.transition(true, Some("performance"));
            assert_eq!(m.wanted, ZERO);
        }
        m.select(true, None);
        assert_eq!(m.wanted, ZERO);
        assert_eq!(release([20, 200], [100, 200]), [false, true]);
        assert_eq!(release([100, 0], ZERO), [false, false]);
    }
}
