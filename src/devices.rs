use crate::{Result, hardware};
use std::fs;

fn put(path: &str, value: &str) -> Result<()> {
    if fs::read_to_string(path)?.trim() == value {
        return Ok(());
    }
    fs::write(path, value)?;
    if fs::read_to_string(path)?.trim() != value {
        return Err(format!("硬件回读不符：{path}").into());
    }
    Ok(())
}
pub fn ac() -> Result<bool> {
    match fs::read_to_string("/sys/class/power_supply/AC/online")?.trim() {
        "1" => Ok(true),
        "0" => Ok(false),
        _ => Err("供电状态未知".into()),
    }
}
const BAT: &str = "/sys/class/power_supply/BAT0";
fn thresholds(start: u8, end: u8) -> Result<()> {
    let current = fs::read_to_string(format!("{BAT}/charge_control_end_threshold"))?
        .trim()
        .parse::<u8>()?;
    let mut pairs = [("start", start), ("end", end)];
    if start >= current {
        pairs.reverse()
    }
    for (name, value) in pairs {
        put(
            &format!("{BAT}/charge_control_{name}_threshold"),
            &value.to_string(),
        )?;
    }
    Ok(())
}
pub fn battery(limits: Option<[u8; 2]>) -> Result<()> {
    let mode = format!("{BAT}/charge_type");
    let Some([start, end]) = limits else {
        return put(&mode, "Standard");
    };
    if ![40, 50, 60, 70, 80, 95].contains(&start)
        || ![60, 70, 80, 90, 100].contains(&end)
        || start >= end
    {
        return Err("充电阈值不受支持或起始值不小于终止值".into());
    }
    let old = hardware::battery();
    let parse = |key: &str| old[key].as_str()?.parse::<u8>().ok();
    let (Some(a), Some(b), Some(prev)) = (parse("start"), parse("end"), old["mode"].as_str())
    else {
        return Err("无法备份充电设置".into());
    };
    if let Err(e) = thresholds(start, end).and_then(|_| put(&mode, "Custom")) {
        thresholds(a, b)
            .and_then(|_| put(&mode, prev))
            .map_err(|r| format!("充电设置失败：{e}，回滚失败：{r}"))?;
        return Err(e);
    }
    Ok(())
}
pub fn color([r, g, b]: [u8; 3]) -> Result<()> {
    let led = "/sys/class/leds/rgb:kbd_backlight";
    if fs::read_to_string(format!("{led}/multi_index"))?.trim() != "red green blue" {
        return Err("键盘颜色通道未知".into());
    }
    put(&format!("{led}/multi_intensity"), &format!("{r} {g} {b}"))
}
