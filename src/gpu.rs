//! Explicit, user-side diagnostics only. Never initialize NVML from the service.
use crate::Result;
use serde_json::{Value, json};
use std::{fs, process::Command};

fn parse(row: &str) -> Result<Value> {
    let cols: Vec<_> = row.split(',').map(str::trim).collect();
    if cols.len() != 5 {
        return Err("NVIDIA 遥测字段不完整".into());
    }
    let field = |i: usize| {
        cols[i]
            .parse::<f64>()
            .ok()
            .filter(|n| n.is_finite() && *n >= 0.)
    };
    let max = field(4).filter(|v| *v <= 200.);
    let draw = field(1).filter(|v| *v <= max.unwrap_or(140.) * 1.3);
    Ok(
        json!({"temp_c":field(0).filter(|v|*v<=115.),"draw_w":draw,"limit_w":field(2),"default_w":field(3),"maximum_w":max,"draw_valid":draw.is_some()}),
    )
}

pub fn diagnose() -> Result<Value> {
    let runtime = fs::read_to_string("/sys/bus/pci/devices/0000:01:00.0/power/runtime_status")?;
    let powerd = Command::new("/usr/bin/systemctl")
        .args(["is-active", "nvidia-powerd.service"])
        .output()?
        .status
        .success();
    let mut v = json!({"runtime":runtime.trim(),"powerd_running":powerd,"telemetry":null});
    if runtime.trim() == "active" {
        let output=Command::new("/usr/bin/timeout").args(["-k","1s","3s","/usr/bin/nvidia-smi","-i","0000:01:00.0","--query-gpu=temperature.gpu,power.draw,power.limit,power.default_limit,power.max_limit","--format=csv,noheader,nounits"]).output()?;
        if !output.status.success() {
            return Err("独显查询失败或超时".into());
        }
        v["telemetry"] = parse(std::str::from_utf8(&output.stdout)?)?;
    }
    Ok(v)
}
#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn invalid_power() {
        let v = parse("51, 590.01, [N/A], 115.00, 140.00").unwrap();
        assert!(v["draw_w"].is_null());
        assert!(v["limit_w"].is_null());
        assert_eq!(v["maximum_w"], 140.);
        assert_eq!(parse("59, 45.1, N/A, 115, 140").unwrap()["draw_w"], 45.1);
    }
}
