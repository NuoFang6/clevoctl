//! CV15S / tuxedo_io 0.3.9 (x86_64). The ioctl size is sizeof(pointer).
use crate::{Result, hardware};
use serde_json::{Value, json};
use std::{fs::File, os::fd::AsRawFd};

const MODE: &str = "/sys/kernel/cv15s_ec/mode";
const RPM: &str = "/sys/kernel/cv15s_ec/rpm";
fn values<const N: usize>(path: &str) -> Option<[u16; N]> {
    std::fs::read_to_string(path)
        .ok()?
        .split_whitespace()
        .map(str::parse)
        .collect::<std::result::Result<Vec<_>, _>>()
        .ok()?
        .try_into()
        .ok()
}
pub fn capabilities() -> Value {
    let [enabled, slow] = values("/sys/kernel/cv15s_ec/modes").unwrap_or_default();
    let mut fan = vec!["auto", "max", "cross", "independent"];
    if enabled == 1 {
        fan.push("full");
        if std::path::Path::new("/sys/kernel/cv15s_ec/payload").exists() {
            fan.push("table");
        }
        if slow == 1 {
            fan.push("slow");
        }
    }
    json!({"fan":fan,"rpm":std::path::Path::new(RPM).exists(),"slow_supported":std::path::Path::new(MODE).exists().then_some(slow==1)})
}
pub fn table() -> Option<[u16; 16]> {
    values("/sys/kernel/cv15s_ec/table")
}
// BIOS ECPM translates D8 values, not the 0x79/0x19 command numbering.
pub fn firmware_mode() -> Option<&'static str> {
    match values::<1>("/sys/kernel/cv15s_ec/profile")?[0] {
        0 => Some("entertainment"),
        1 | 4 => Some("performance"),
        2 => Some("quiet"),
        3 => Some("power_saving"),
        _ => None,
    }
}
pub fn mode_status() -> Option<u16> {
    values::<1>("/sys/kernel/cv15s_ec/fan_state")
        .map(|a| a[0])
        .or_else(|| values::<3>("/sys/kernel/cv15s_ec/status").map(|a| a[0]))
}
pub fn native_fan(preset: &crate::policy::Preset) -> Result<()> {
    let Some((cmd, expected)) = preset.fan.ec_mode() else {
        return Ok(());
    };
    if cmd == "auto" && !values::<2>("/sys/kernel/cv15s_ec/modes").is_some_and(|a| a[0] == 1) {
        return Ok(());
    }
    if cmd == "max_q" {
        return Err("本机 Max-Q 实测退回自动".into());
    }
    let command = match (cmd, preset.ec_curve) {
        ("table", Some(rows)) => format!(
            "table {}",
            rows.into_iter()
                .flatten()
                .map(|v| v.to_string())
                .collect::<Vec<_>>()
                .join(" ")
        ),
        _ => cmd.to_owned(),
    };
    std::fs::write(MODE, command).map_err(|e| format!("EC 模式不可用：{e}"))?;
    let mut last = None;
    for _ in 0..4 {
        last = mode_status();
        if last.is_some_and(|raw| {
            preset.fan.matches_ec(
                raw,
                &preset.mode,
                if raw == 8 && cmd == "auto" {
                    firmware_mode()
                } else {
                    None
                },
            )
        }) {
            return Ok(());
        }
        std::thread::sleep(std::time::Duration::from_millis(45));
    }
    Err(format!("EC 模式 {cmd} 未通过状态回读（预期 {expected}，实际 {last:?}）").into())
}
pub struct Ec(File);
impl Ec {
    pub fn open() -> Result<Self> {
        hardware::require_cv15s()?;
        let ec = Self(File::open("/dev/tuxedo_io")?);
        if !ec.read(0)?.starts_with(b"clevo_acpi\0") {
            return Err("需要 clevo_acpi".into());
        }
        Ok(ec)
    }
    pub fn supported() -> Result<()> {
        let version = std::fs::read_to_string("/sys/module/tuxedo_io/version")?;
        let bios = std::fs::read_to_string("/sys/class/dmi/id/bios_version")?;
        if version.trim() != "0.3.9" || bios.trim() != "1.07.17THZX5" {
            return Err("驱动或 BIOS 变化，须复核接口后再接管".into());
        }
        Ok(())
    }
    fn read(&self, n: u8) -> Result<[u8; 64]> {
        let mut buf = [0u8; 64];
        // SAFETY: callers only request a fixed interface name or one u32.
        if unsafe {
            libc::ioctl(
                self.0.as_raw_fd(),
                0x8008_ed00 | n as libc::c_ulong,
                buf.as_mut_ptr(),
            )
        } < 0
        {
            return Err(std::io::Error::last_os_error().into());
        }
        Ok(buf)
    }
    fn write(&self, n: u8, value: u32) -> Result<()> {
        // SAFETY: W_CL_* copies a single u32 from this live pointer.
        if unsafe {
            libc::ioctl(
                self.0.as_raw_fd(),
                0x4008_ee00 | n as libc::c_ulong,
                &value as *const u32,
            )
        } < 0
        {
            return Err(std::io::Error::last_os_error().into());
        }
        Ok(())
    }
    pub fn automatic(&self) -> Result<()> {
        let result = if values::<2>("/sys/kernel/cv15s_ec/modes").is_some_and(|a| a[0] == 1) {
            std::fs::write(MODE, "release")
        } else {
            Ok(())
        };
        self.write(0x11, 0x0f)?;
        result?;
        Ok(())
    }
    pub fn mode(&self, name: &str) -> Result<()> {
        self.write(
            0x15,
            match name {
                "quiet" => 0,
                "power_saving" => 1,
                "performance" => 2,
                "entertainment" => 3,
                _ => return Err("未知固件档位".into()),
            },
        )
    }
    pub fn camera(&self) -> Result<bool> {
        match self.read(0x13)?[0] {
            0 => Ok(false),
            1 => Ok(true),
            _ => Err("摄像头状态无效".into()),
        }
    }
    pub fn set_camera(&self, on: bool) -> Result<()> {
        if self.camera()? != on {
            self.write(0x12, on.into())?;
        }
        if self.camera()? != on {
            return Err("摄像头回读失败".into());
        }
        Ok(())
    }
    pub fn channels(&self) -> Result<[[u8; 4]; 3]> {
        let mut data = [[0; 4]; 3];
        for (i, raw) in data.iter_mut().enumerate() {
            raw.copy_from_slice(&self.read(0x10 + i as u8)?[..4]);
        }
        Ok(data)
    }
    pub fn set_fans(&self, duty: [u8; 2], third: u8) -> Result<()> {
        if !duty
            .iter()
            .all(|n| *n == 0 || (crate::policy::MIN_DUTY..=100).contains(n))
        {
            return Err("风扇指令越界".into());
        }
        let [a, b] = duty.map(|n| ((u32::from(n) * 255 + 50) / 100) as u8);
        self.write(0x10, u32::from_le_bytes([a, b, third, 0]))
    }
    pub fn report(&self) -> Result<Value> {
        let rpm = values::<2>(RPM);
        let mut channels = Vec::new();
        for (i, raw) in self.channels()?.iter().enumerate() {
            let valid = (2..=115).contains(&raw[2]);
            channels.push(json!({"channel":i+1,"rpm":rpm.and_then(|pair|pair.get(i).copied()).filter(|&n|n<=15000),"raw":raw,"temp_c":valid.then_some(raw[2]),"duty_pct_estimate":valid.then_some((f64::from(raw[0])*100./255.).round())}));
        }
        Ok(json!({"interface":"clevo_acpi","channels":channels,"capabilities":capabilities()}))
    }
}
