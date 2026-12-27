use crate::{Result, hardware};
use serde_json::Value;
use std::process::Command;

const BUS: &str = "com.tuxedocomputers.tccd";
fn call(method: &str, args: &[&str]) -> Result<Value> {
    let output = Command::new("/usr/bin/busctl")
        .args([
            "--system",
            "--timeout=2s",
            "--auto-start=no",
            "--json=short",
            "call",
            BUS,
            "/com/tuxedocomputers/tccd",
            BUS,
            method,
        ])
        .args(args)
        .output()?;
    if !output.status.success() {
        return Err(format!(
            "{method}: {}",
            String::from_utf8_lossy(&output.stderr).trim()
        )
        .into());
    }
    let result: Value = serde_json::from_slice(&output.stdout)?;
    let data = &result["data"][0];
    if method.ends_with("JSON") {
        return Ok(serde_json::from_str(
            data.as_str().ok_or("TCC JSON 类型异常")?,
        )?);
    }
    Ok(data.clone())
}
pub fn active() -> Result<Value> {
    call("GetActiveProfileJSON", &[])
}
pub fn sensors() -> Result<Value> {
    call("GetFanDataJSON", &[])
}
pub fn profiles() -> Result<Vec<Value>> {
    Ok(serde_json::from_value(call("GetProfilesJSON", &[])?)?)
}
pub fn capabilities() -> Value {
    let mut out = serde_json::Map::new();
    for key in [
        "ODMProfilesAvailable",
        "ODMPowerLimitsJSON",
        "GetNVIDIAPowerCTRLAvailable",
        "GetFansMinSpeed",
        "GetFansOffAvailable",
        "GetFnLockSupported",
        "GetKeyboardCapabilitiesJSON",
        "WebcamSWAvailable",
    ] {
        out.insert(key.into(), call(key, &[]).unwrap_or(Value::Null));
    }
    Value::Object(out)
}
fn set(method: &str, arg: &str) -> Result<()> {
    hardware::require_cv15s()?;
    if call(method, &["s", arg])? != true {
        return Err(format!("TCC 拒绝 {method}").into());
    }
    Ok(())
}
pub fn select(name: &str) -> Result<()> {
    let list = profiles()?;
    let mut matches = list.iter().filter(|p| p["name"] == name || p["id"] == name);
    let p = matches.next().ok_or("未找到方案")?;
    if matches.next().is_some() {
        return Err("名称重复，请使用 ID".into());
    }
    let id = p["id"].as_str().ok_or("缺少方案 ID")?;
    set("SetTempProfileById", id)?;
    if active()?["id"] != id {
        return Err("请求已发送，但未确认当前方案，请检查 status".into());
    }
    println!("TCC 临时方案：{}（非固件回读）", p["name"]);
    Ok(())
}
pub fn charge(mode: &str) -> Result<()> {
    let b = hardware::battery();
    if mode == "Custom" {
        let parse = |k: &str| b[k].as_str()?.parse::<u8>().ok();
        match (parse("start"), parse("end")) {
            (Some(s), Some(e)) if s < e && e <= 100 => (),
            _ => return Err("无法确认有效的充电阈值".into()),
        }
    }
    if b["mode"] != mode {
        set("SetChargeType", mode)?;
    }
    let after = hardware::battery();
    if after["mode"] != mode {
        return Err("充电模式回读不一致，请检查 status".into());
    }
    println!("{after}");
    Ok(())
}
