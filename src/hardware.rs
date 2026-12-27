use crate::Result;
use serde_json::{Value, json};
use std::fs;

fn text(path: &str) -> Option<String> {
    Some(fs::read_to_string(path).ok()?.trim().to_owned())
}
fn number(path: &str) -> Option<u64> {
    text(path)?.parse().ok()
}
fn dmi(key: &str) -> Option<String> {
    text(&format!("/sys/class/dmi/id/{key}"))
}
pub fn require_cv15s() -> Result<()> {
    if dmi("sys_vendor").as_deref() != Some("HASEE Computer")
        || dmi("product_name").as_deref() != Some("CV15S")
        || dmi("board_name").as_deref() != Some("CV15S")
    {
        return Err("非神舟 CV15S，拒绝机型专属操作".into());
    }
    Ok(())
}
pub fn package_temp() -> Option<f64> {
    // Cache only the sensor path, never the temperature. Rediscover after a driver reload.
    thread_local! {
        static SENSOR: std::cell::RefCell<Option<std::path::PathBuf>> = const { std::cell::RefCell::new(None) };
    }
    let temp = SENSOR
        .with_borrow_mut(|path| {
            if let Some(p) = path.as_ref()
                && let Ok(value) = fs::read_to_string(p)
            {
                return Some(value);
            }
            let dir = fs::read_dir("/sys/devices/platform/coretemp.0/hwmon")
                .ok()?
                .flatten()
                .next()?
                .path();
            let input = dir.join("temp1_input");
            let value = fs::read_to_string(&input).ok()?;
            *path = Some(input);
            Some(value)
        })?
        .trim()
        .parse::<u64>()
        .ok()?;
    Some(temp as f64 / 1000.)
}
pub fn battery() -> Value {
    let field = |key: &str| text(&format!("/sys/class/power_supply/BAT0/{key}"));
    json!({"full_uah":field("charge_full"),"design_uah":field("charge_full_design"),"cycles":field("cycle_count"),"capacity":field("capacity"),"status":field("status"),"mode":field("charge_type"),"start":field("charge_control_start_threshold"),"end":field("charge_control_end_threshold"),"ac":number("/sys/class/power_supply/AC/online")})
}
pub fn keyboard_state() -> (Option<u64>, Option<String>) {
    (
        number("/sys/class/leds/rgb:kbd_backlight/brightness"),
        text("/sys/class/leds/rgb:kbd_backlight/multi_intensity"),
    )
}
pub fn snapshot() -> Value {
    let (brightness, rgb) = keyboard_state();
    let cpu = |key: &str| text(&format!("/sys/devices/system/cpu/cpu0/cpufreq/{key}"));
    let power = |i: u8| {
        number(&format!(
            "/sys/class/powercap/intel-rapl:0/constraint_{i}_power_limit_uw"
        ))
        .map(|n| n as f64 / 1e6)
    };
    json!({"model":dmi("product_name"),"bios":dmi("bios_version"),"cpu_c":package_temp(),"epp":cpu("energy_performance_preference"),"cpu0_max_khz":cpu("scaling_max_freq"),"pl1_w":power(0),"pl2_w":power(1),"battery":battery(),
 "gpu_runtime":text("/sys/bus/pci/devices/0000:01:00.0/power/runtime_status"),"brightness":brightness,"keyboard_rgb":rgb,"tuxedo_io":text("/sys/module/tuxedo_io/version")})
}
