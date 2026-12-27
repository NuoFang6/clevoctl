use crate::{
    Result, devices,
    discharge::{LOCKED, Protection, TARGET, Trend},
    ec::Ec,
    hardware,
    policy::{Config, Control, Ramp},
};
use serde::{Deserialize, Serialize};
use serde_json::{Value, json};
use std::{
    ffi::CStr,
    fs,
    io::{Read, Write},
    os::{
        fd::AsRawFd,
        unix::{
            fs::PermissionsExt,
            net::{UnixListener, UnixStream},
        },
    },
    path::Path,
    time::{Duration, Instant},
};

pub const SOCKET: &str = "/run/clevoctl/control";
const STATE: &str = "/var/lib/clevoctl/config.json";
const KEYBOARD_STATE: &str = "/var/lib/clevoctl/keyboard-timeout.json";
const KEYBOARD_TIMEOUT: &str = "/sys/kernel/cv15s_ec/keyboard_timeout";
const PROTECTION: &str = "/var/lib/clevoctl/battery-protection.json";
const TIMEOUT: Duration = Duration::from_secs(3);
#[link(name = "systemd")]
unsafe extern "C" {
    fn sd_notify(unset: libc::c_int, state: *const libc::c_char) -> libc::c_int;
}
fn notify(state: &CStr) -> Result<()> {
    // SAFETY: the state string is NUL terminated and valid for the call.
    if unsafe { sd_notify(0, state.as_ptr()) } <= 0 {
        return Err("需要由 systemd 监督运行".into());
    }
    Ok(())
}
#[derive(Serialize, Deserialize)]
#[serde(
    tag = "action",
    content = "value",
    rename_all = "snake_case",
    deny_unknown_fields
)]
pub enum Request {
    Status,
    Offset(Option<crate::policy::Offsets>),
    Config,
    Save(Config),
    Review(Box<Review>),
    Select(String),
    Cycle { all: bool },
    Rotate(Vec<String>),
    Follow,
    Camera(bool),
    Color([u8; 3]),
    Indicator { expected: [u8; 3], rgb: [u8; 3] },
    KeyboardTimeout(u16),
    Battery(Option<[u8; 2]>),
    BatteryProtection(bool),
    Auto,
    Resume,
    Preview([u8; 2]),
}

pub fn client(request: Request) -> Result<Value> {
    let mut s = UnixStream::connect(SOCKET).map_err(|e| format!("独立服务不可用：{e}"))?;
    s.set_read_timeout(Some(TIMEOUT))?;
    s.set_write_timeout(Some(TIMEOUT))?;
    s.write_all(&serde_json::to_vec(&request)?)?;
    s.shutdown(std::net::Shutdown::Write)?;
    let reply: Value = serde_json::from_reader(s.take(131072))?;
    if let Some(err) = reply["error"].as_str() {
        return Err(err.to_owned().into());
    }
    Ok(reply["data"].clone())
}
fn load() -> Result<Config> {
    if Path::new(STATE).try_exists()? {
        Config::decode(serde_json::from_slice(&fs::read(STATE)?)?)
    } else {
        Ok(Config::default())
    }
}
fn atomic_save(path: &str, value: &impl serde::Serialize) -> Result<()> {
    let stage = format!("{path}.new");
    let mut f = fs::File::create(&stage)?;
    f.write_all(&serde_json::to_vec_pretty(value)?)?;
    f.sync_all()?;
    fs::rename(stage, path)?;
    Ok(())
}
#[derive(Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct Review {
    base: Config,
    draft: Config,
    expected: Option<Value>,
}

enum SaveMode {
    Direct,
    Preview,
    Confirm(Value),
}

struct Plan {
    next: String,
    follow: bool,
    apply: bool,
}
impl Plan {
    fn new(old: &Config, draft: &Config, selected: &str, follow: bool, ac: bool) -> Self {
        let follow = follow || !draft.profiles.contains_key(selected);
        let next = if follow {
            draft.bound(ac)
        } else {
            selected.to_owned()
        };
        let apply = !old.profiles[selected].same_control(&draft.profiles[&next]);
        Self {
            next,
            follow,
            apply,
        }
    }
}

// Only report externally observed modes. An unexpected code remains a diagnostic.
fn override_mode(fan: Control, raw: Option<u16>) -> Option<Control> {
    match raw {
        Some(16) if fan != Control::Full => Some(Control::Full),
        Some(2) if fan.ec_mode().is_some() && fan != Control::Auto => Some(Control::Auto),
        _ => None,
    }
}

fn next_profile(config: &Config, current: &str, order: &[String]) -> Result<String> {
    let mut valid = Vec::new();
    for name in order {
        if config.profiles.contains_key(name) && !valid.contains(&name) {
            valid.push(name);
        }
    }
    if valid.len() < 2 {
        return Err("Fn+3 需要至少两个已保存的方案，请重新选择".into());
    }
    let index = valid
        .iter()
        .position(|s| s.as_str() == current)
        .map_or(0, |i| (i + 1) % valid.len());
    Ok(valid[index].clone())
}

fn next_mode(current: &str, all: bool) -> &'static str {
    if all {
        let modes = crate::policy::MODES;
        if let Some(i) = modes.iter().position(|m| *m == current) {
            return modes[(i + 1) % modes.len()];
        }
    }
    if current == "performance" {
        "entertainment"
    } else {
        "performance"
    }
}

fn timeout_valid(seconds: u16) -> bool {
    seconds == 0 || (5..=3600).contains(&seconds)
}

#[derive(Default)]
struct KeyboardTimer {
    seconds: Option<u16>,
    error: Option<String>,
}
impl KeyboardTimer {
    fn send(&mut self, seconds: u16) -> Result<()> {
        if !timeout_valid(seconds) {
            return Err("背光超时应为 5–3600 秒或 0（关闭）".into());
        }
        fs::write(KEYBOARD_TIMEOUT, seconds.to_string())
            .map_err(|e| format!("原厂背光计时器下发失败：{e}"))?;
        self.seconds = Some(seconds);
        self.error = None;
        Ok(())
    }
    fn restore(&mut self) -> Result<()> {
        if Path::new(KEYBOARD_STATE).try_exists()? {
            self.send(serde_json::from_slice(&fs::read(KEYBOARD_STATE)?)?)?;
        }
        Ok(())
    }
    fn set(&mut self, seconds: u16) -> Result<()> {
        self.send(seconds)?;
        if let Err(e) = atomic_save(KEYBOARD_STATE, &seconds) {
            let note = format!("计时器已下发，但未能保存：{e}");
            self.error = Some(note.clone());
            return Err(note.into());
        }
        Ok(())
    }
}

struct Service {
    keyboard: KeyboardTimer,
    ec: Ec,
    offsets: crate::offsets::Manager,
    config: Config,
    selected: String,
    follow: bool,
    ac: bool,
    started: Instant,
    ramp: Ramp,
    last: Option<[u8; 2]>,
    fault: Option<String>,
    hold: bool,
    protection: Protection,
    trend: Trend,
    eco: crate::eco::Limiter,
}

fn allowed(protection: Protection, req: &Request) -> bool {
    !protection.locked()
        || !matches!(
            req,
            Request::Select(_)
                | Request::Rotate(_)
                | Request::Cycle { .. }
                | Request::Follow
                | Request::BatteryProtection(_)
        )
}

impl Service {
    fn protect(&mut self, volts: Option<f64>, readback: Option<&str>) -> Result<()> {
        if self.ac || self.protection == Protection::Off {
            return Ok(());
        }
        if self.protection == Protection::Armed {
            let Some(reason) = self
                .trend
                .update(self.started.elapsed().as_secs_f64(), volts)
            else {
                return Ok(());
            };
            if !matches!(devices::ac(), Ok(false)) {
                return Ok(());
            }
            self.protection = reason;
            self.follow = false;
            self.selected = TARGET.into();
            eprintln!(
                "压降保护 {reason:?}，整包 {:.3} V，请求锁定省电档",
                volts.unwrap_or_default()
            );
            let result = self.activate(TARGET.into(), false);
            if let Err(e) = atomic_save(PROTECTION, &reason) {
                eprintln!("无法持久化省电锁：{e}");
            }
            return result;
        }
        if readback.is_some_and(|mode| mode != TARGET) && matches!(devices::ac(), Ok(false)) {
            eprintln!("保护锁定期间档位偏离，重新请求省电档");
            self.ec.mode(TARGET)?;
        }
        Ok(())
    }
    fn apply(&mut self, name: String, follow: bool) -> Result<()> {
        if !self.config.profiles.contains_key(&name) {
            return Err("方案不存在".into());
        }
        if let Err(e) = self.activate(name, follow) {
            self.fallback(e.to_string())?;
            return Err(e);
        }
        Ok(())
    }
    // Boot and power transitions handle fallback in the control loop.
    fn activate(&mut self, name: String, follow: bool) -> Result<()> {
        if self.protection.locked() && (name != TARGET || follow) {
            return Err(LOCKED.into());
        }
        let preset = &self.config.profiles[&name];
        self.offsets.transition(self.ac, Some(&preset.mode));
        self.hold = true;
        self.last = None;
        self.ramp = Ramp::default();
        self.ec.automatic()?;
        self.ec.mode(&preset.mode)?;
        crate::ec::native_fan(preset)?;
        self.selected = name;
        self.follow = follow;
        self.hold = false;
        self.fault = None;
        self.control()
    }
    fn tick(&mut self, raw: Option<u16>, mode: Option<&str>, fresh: bool) -> Result<()> {
        let ac = devices::ac()?;
        let saving = !self.hold
            && self.config.profiles[&self.selected].mode == TARGET
            && mode == Some(TARGET);
        let data = if !ac && (saving || self.protection == Protection::Armed) {
            fs::read_to_string("/sys/class/power_supply/BAT0/uevent").unwrap_or_default()
        } else {
            String::new()
        };
        let volts = crate::discharge::voltage(&data);
        let watts = if saving {
            crate::discharge::load(&data, volts)
        } else {
            None
        };
        self.eco.update(ac, watts);
        let readback = if fresh { mode } else { None };
        if ac != self.ac {
            self.trend = Trend::default();
            if ac && self.protection.locked() {
                self.protection = self.protection.on_power(ac);
                if let Err(e) = atomic_save(PROTECTION, &self.protection) {
                    eprintln!("清除省电锁记录失败：{e}");
                }
                eprintln!("已接电，解除省电锁并恢复插电方案");
            }
            self.ac = ac;
            if ac {
                return self.activate(self.config.bound(true), true);
            }
            self.protect(volts, readback)?;
            if self.protection.locked() {
                return Ok(());
            }
            return self.activate(self.config.bound(false), true);
        }
        self.protect(volts, readback)?;
        if self.hold
            && self.fault.is_some()
            && hardware::package_temp().is_some()
            && !self.protection.locked()
        {
            return self.activate(self.selected.clone(), self.follow);
        }
        let fan = self.config.profiles[&self.selected].fan;
        if fan.ec_mode().is_none() && override_mode(fan, raw) == Some(Control::Full) {
            // Fn+1 takes precedence over the software loop. Re-send duty after it ends.
            self.last = None;
            return Ok(());
        }
        self.control()
    }
    fn control(&mut self) -> Result<()> {
        let p = &self.config.profiles[&self.selected];
        if self.hold || p.fan.ec_mode().is_some() {
            return Ok(());
        }
        let raw = self.ec.channels()?;
        let package = hardware::package_temp().ok_or("CPU 温度缺失")?.ceil() as u8;
        if self.last.is_none() {
            self.ramp = Ramp::from_channels(raw);
        }
        let Some(target) =
            p.target_running([raw[0][2], raw[1][2]], package, self.ramp.running())?
        else {
            return Ok(());
        };
        let duty = self
            .ramp
            .step(target, self.started.elapsed().as_secs(), p.delay);
        if self.last != Some(duty) {
            self.ec.set_fans(duty, raw[2][0])?;
            self.last = Some(duty);
        } else if (0..2)
            .any(|i| raw[i][0].abs_diff(((u32::from(duty[i]) * 255 + 50) / 100) as u8) > 5)
        {
            return Err("风扇指令与回读不符".into());
        }
        Ok(())
    }
    fn fallback(&mut self, error: String) -> Result<()> {
        eprintln!("{error}，请求 EC 自动散热");
        self.eco.update(false, None);
        self.hold = true;
        self.last = None;
        self.offsets.select(false, None);
        self.fault = Some(error);
        self.ec.automatic()
    }
    fn status(&self) -> Result<Value> {
        let mut v = hardware::snapshot();
        let p = &self.config.profiles[&self.selected];
        let ec = self.ec.report()?;
        v["ec_temp_c"] = json!([ec["channels"][0]["temp_c"], ec["channels"][1]["temp_c"]]);
        v["ec"] = ec;
        v["hold"] = json!(self.hold);
        v["profile"] = json!(self.selected);
        v["odm_request"] = json!(p.mode);
        let actual = crate::ec::firmware_mode();
        v["odm_readback"] = json!(actual);
        let requested = if self.hold { Control::Auto } else { p.fan };
        let raw = crate::ec::mode_status();
        let external = override_mode(requested, raw);
        v["fan_request"] = json!(requested);
        v["fan"] = json!(external.unwrap_or(requested));
        v["fan_override"] = json!(external);
        v["ec_mode_raw"] = json!(raw);
        if requested.ec_mode().is_some() {
            v["ec_mode_matches"] = json!(raw.map(|d| requested.matches_ec(d, &p.mode, actual)));
        }
        if requested == Control::Table && external.is_none() {
            v["ec_table"] = json!(crate::ec::table());
        }
        v["fan_target"] = json!(self.last.filter(|_| external.is_none()));
        v["camera"] = json!(self.ec.camera().ok());
        v["keyboard_timeout_supported"] = json!(Path::new(KEYBOARD_TIMEOUT).exists());
        v["keyboard_timeout"] = json!(self.keyboard.seconds);
        v["keyboard_timeout_error"] = json!(self.keyboard.error);
        v["battery_protection"] = json!(self.protection);
        v["battery_locked"] = json!(self.protection.locked());
        v["follow"] = json!(self.follow);
        v["fault"] = json!(self.fault);
        v["low_battery_limits"] = json!(self.eco.active);
        v["power_note"] = if self.eco.active {
            json!("低电 · CPU 42% / 核显 1050 MHz")
        } else {
            json!("固件管理 · 只读")
        };
        v["preset_defaults"] = json!(Config::default().profiles["performance"]);
        v["offset_note"] = json!(self.offsets.status());
        v["offset_request"] = json!(self.offsets.temporary);
        v["backend"] = json!("native");
        Ok(v)
    }
    fn save(&mut self, c: Config, review: SaveMode) -> Result<Option<Value>> {
        c.validate()?;
        let caps = crate::ec::capabilities();
        for p in c.profiles.values() {
            if p.fan.ec_mode().is_some() && !caps["fan"].as_array().unwrap().contains(&json!(p.fan))
            {
                return Err("本机未启用此原厂风扇模式".into());
            }
        }
        let Plan {
            next,
            follow,
            apply,
        } = Plan::new(&self.config, &c, &self.selected, self.follow, self.ac);
        if !matches!(review, SaveMode::Direct) {
            if devices::ac()? != self.ac {
                return Err("供电正在切换，请稍后重新核对".into());
            }
            let requested = if self.hold {
                Control::Auto
            } else {
                self.config.profiles[&self.selected].fan
            };
            let raw = crate::ec::mode_status();
            let plan = json!({
                "profile":self.selected,"follow":self.follow,"ac":self.ac,"hold":self.hold,
                "fault":self.fault,"offset":self.offsets.temporary,"next":next,
                "next_follow":follow,"apply":apply,"ec_mode_raw":raw,"odm_readback":crate::ec::firmware_mode(),
                "fan_override":override_mode(requested,raw)
            });
            let SaveMode::Confirm(expected) = review else {
                return Ok(Some(plan));
            };
            if expected != plan {
                return Err("运行状态已变化，请重新核对后保存".into());
            }
        }
        if !apply {
            atomic_save(STATE, &c)?;
            self.config = c;
            self.selected = next;
            self.follow = follow;
            return Ok(None);
        }
        let prev = self.selected.clone();
        let (was_follow, was_hold, fault) = (self.follow, self.hold, self.fault.clone());
        let old = std::mem::replace(&mut self.config, c);
        if let Err(e) = self
            .apply(next, follow)
            .and_then(|_| atomic_save(STATE, &self.config))
        {
            self.config = old;
            self.selected = prev.clone();
            self.follow = was_follow;
            let restored = if was_hold {
                self.hold = true;
                self.last = None;
                self.fault = fault;
                self.ec
                    .automatic()
                    .and_then(|_| self.ec.mode(&self.config.profiles[&prev].mode))
            } else {
                self.apply(prev, was_follow)
            };
            if let Err(restore) = restored {
                self.fallback(format!("保存失败：{e}；恢复失败：{restore}"))?;
            }
            return Err(e);
        }
        Ok(None)
    }
    fn request(&mut self, req: Request) -> Result<Value> {
        if !allowed(self.protection, &req) {
            return Err(LOCKED.into());
        }
        match req {
            Request::BatteryProtection(enabled) => {
                let next = if enabled {
                    Protection::Armed
                } else {
                    Protection::Off
                };
                if self.protection != next {
                    atomic_save(PROTECTION, &next)?;
                    self.protection = next;
                    self.trend = Trend::default();
                }
            }
            Request::Status => return self.status(),
            Request::Config => return Ok(serde_json::to_value(&self.config)?),
            Request::Save(c) => {
                self.save(c, SaveMode::Direct)?;
            }
            Request::Review(review) => {
                let Review {
                    base,
                    draft,
                    expected,
                } = *review;
                if base != self.config {
                    return Err("保存版本已变化，请重新读取后再编辑；草稿尚未提交".into());
                }
                return self
                    .save(draft, expected.map_or(SaveMode::Preview, SaveMode::Confirm))
                    .and_then(|plan| match plan {
                        Some(plan) => Ok(plan),
                        None => self.status(),
                    });
            }
            Request::Rotate(order) => {
                let next = next_profile(&self.config, &self.selected, &order)?;
                self.apply(next, false)?;
            }
            Request::Cycle { all } => {
                let current = crate::ec::firmware_mode()
                    .map_or(self.config.profiles[&self.selected].mode.as_str(), |m| m);
                self.apply(next_mode(current, all).into(), false)?;
            }
            Request::Select(name) => self.apply(name, false)?,
            Request::Follow => self.apply(self.config.bound(self.ac), true)?,
            Request::Offset(value) => {
                if value.is_some_and(|o| {
                    !o.valid()
                        || !o.enabled
                        || !self.ac
                        || self.fault.is_some()
                        || !devices::ac().unwrap_or(false)
                        || crate::ec::firmware_mode() != Some("performance")
                        || self.config.profiles[&self.selected].mode != "performance"
                }) {
                    return Err("仅插电性能档可临时超频，请核对幅度".into());
                }
                self.offsets.select(self.ac, value);
            }
            Request::Resume => self.apply(self.selected.clone(), self.follow)?,
            Request::Auto => {
                self.ec.automatic()?;
                self.hold = true;
                self.last = None;
                self.fault = None;
            }
            Request::Color(rgb) => devices::color(rgb)?,
            Request::KeyboardTimeout(seconds) => self.keyboard.set(seconds)?,
            Request::Indicator { expected, rgb } => {
                // A KDE color change between sampling and our write takes precedence.
                let [r, g, b] = expected;
                let (brightness, current) = hardware::keyboard_state();
                if current != Some(format!("{r} {g} {b}")) || brightness.unwrap_or(0) == 0 {
                    return Ok(json!({"applied":false}));
                }
                devices::color(rgb)?;
                return Ok(json!({"applied":true}));
            }
            Request::Camera(on) => self.ec.set_camera(on)?,
            Request::Battery(limits) => devices::battery(limits)?,
            Request::Preview(t) => {
                let package = hardware::package_temp().ok_or("CPU 温度缺失")?.ceil() as u8;
                return Ok(json!({
                    "temp_c": t,
                    "package_temp_c": package,
                    "target_pct": self.config.profiles[&self.selected].target(t, package)?,
                    "simulation_only": true
                }));
            }
        }
        self.status()
    }
    fn handle(&mut self, mut s: UnixStream) -> Result<()> {
        let limit = Duration::from_millis(250);
        s.set_read_timeout(Some(limit))?;
        s.set_write_timeout(Some(limit))?;
        let mut data = Vec::new();
        let deadline = Instant::now() + limit;
        loop {
            let mut buf = [0; 4096];
            let n = s.read(&mut buf)?;
            if n == 0 {
                break;
            }
            data.extend_from_slice(&buf[..n]);
            if data.len() > 32768 || Instant::now() > deadline {
                return Err("请求过大或已超时".into());
            }
        }
        let reply = match serde_json::from_slice::<Request>(&data) {
            Ok(req) => match self.request(req) {
                Ok(v) => json!({"data":v}),
                Err(e) => {
                    json!({"error":e.to_string()})
                }
            },
            Err(e) => json!({"error":e.to_string()}),
        };
        s.write_all(&serde_json::to_vec(&reply)?)?;
        Ok(())
    }
}
pub fn run() -> Result<()> {
    Ec::supported()?;
    let ec = Ec::open()?;
    let config = load()?;
    let ac = devices::ac()?;
    let saved = match fs::read(PROTECTION) {
        Ok(data) => serde_json::from_slice::<Protection>(&data)?,
        Err(e) if e.kind() == std::io::ErrorKind::NotFound => Protection::default(),
        Err(e) => return Err(e.into()),
    };
    let protection = saved.on_power(ac);
    if saved != protection {
        atomic_save(PROTECTION, &protection)?;
    }
    let selected = if protection.locked() {
        TARGET.into()
    } else {
        config.bound(ac)
    };
    let uid = std::env::var("CLEVO_UID")?.parse::<u32>()?;
    if Path::new(SOCKET).try_exists()? {
        fs::remove_file(SOCKET)?;
    }
    let listener = UnixListener::bind(SOCKET)?;
    fs::set_permissions(SOCKET, fs::Permissions::from_mode(0o600))?;
    std::os::unix::fs::chown(SOCKET, Some(uid), None)?;
    listener.set_nonblocking(true)?;
    let mut keyboard = KeyboardTimer::default();
    if let Err(e) = keyboard.restore() {
        eprintln!("{e}");
        keyboard.error = Some(e.to_string());
    }
    let mut state = Service {
        keyboard,
        offsets: Default::default(),
        ec,
        config,
        selected: selected.clone(),
        ac,
        protection,
        trend: Trend::default(),
        eco: Default::default(),
        follow: !protection.locked(),
        started: Instant::now(),
        ramp: Ramp::default(),
        last: None,
        fault: None,
        hold: true,
    };
    notify(c"STATUS=CV15S: initializing")?;
    if let Err(e) = state.activate(selected, !protection.locked()) {
        // Sensor availability can lag boot/resume. Stay observable in EC mode.
        state.fallback(e.to_string())?;
    }
    notify(c"READY=1")?;
    let mut observed = None;
    let mut mode = None;
    let mut next_mode = Instant::now();
    let mut next = Instant::now() + Duration::from_secs(1);
    loop {
        let mut poll = libc::pollfd {
            fd: listener.as_raw_fd(),
            events: libc::POLLIN,
            revents: 0,
        };
        let wait = next.saturating_duration_since(Instant::now()).as_millis() as i32;
        // SAFETY: poll points to one initialized descriptor owned by the listener.
        if unsafe { libc::poll(&mut poll, 1, wait.max(1)) } < 0 {
            return Err(std::io::Error::last_os_error().into());
        }
        if Instant::now() >= next {
            // Wake a hidden tray only on state changes, without launching a CLI every second.
            let raw = crate::ec::mode_status();
            // A temporary GPU offset needs immediate mode checks; otherwise share D8 with the protection loop.
            let fresh = state.offsets.temporary.is_some() || Instant::now() >= next_mode;
            if fresh {
                mode = crate::ec::firmware_mode();
                next_mode = Instant::now() + Duration::from_secs(3);
            }
            let sample = (
                raw,
                mode,
                state.ec.camera().ok(),
                hardware::keyboard_state(),
                state.protection,
                state.eco.active,
                state.selected.clone(),
                state.follow,
                state.hold,
                state.ac,
                state.fault.is_some(),
            );
            if observed.as_ref() != Some(&sample) {
                if observed.is_some() {
                    let _ = fs::write("/run/clevoctl/changed.new", b"").and_then(|()| {
                        fs::rename("/run/clevoctl/changed.new", "/run/clevoctl/changed")
                    });
                }
                observed = Some(sample);
            }
            if state.offsets.temporary.is_some() {
                state.offsets.transition(state.ac, mode);
            }
            if let Err(e) = state.tick(raw, mode, fresh) {
                state.fallback(e.to_string())?;
            }
            state.offsets.poll();
            notify(c"WATCHDOG=1")?;
            next = Instant::now() + Duration::from_secs(1);
        }
        if let Ok((stream, _)) = listener.accept()
            && let Err(e) = state.handle(stream)
        {
            eprintln!("请求失败：{e}");
        }
    }
}
pub fn recover() -> Result<()> {
    let _ = fs::remove_file(SOCKET);
    let eco = crate::eco::recover();
    let fan = Ec::open().and_then(|ec| ec.automatic());
    let gpu = crate::offsets::recover();
    eco.and(fan).and(gpu)
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn protection_blocks_profile_changes_and_disable() {
        for req in [
            Request::Select("performance".into()),
            Request::Cycle { all: false },
            Request::Rotate(vec![]),
            Request::Follow,
            Request::BatteryProtection(false),
            Request::BatteryProtection(true),
        ] {
            for reason in [Protection::Drop, Protection::Low, Protection::Near] {
                assert!(!allowed(reason, &req));
                assert!(allowed(reason.on_power(true), &req));
            }
        }
        assert!(allowed(Protection::Low, &Request::Status));
        let old = Config::default();
        let mut draft = old.clone();
        draft.battery = "performance".into();
        let plan = Plan::new(&old, &draft, TARGET, false, false);
        assert_eq!(plan.next, TARGET);
        assert!(!plan.follow && !plan.apply);
    }
    #[test]
    fn keyboard_timeout_bounds() {
        for seconds in [0, 5, 30, 300, 3600] {
            assert!(timeout_valid(seconds));
        }
        for seconds in [1, 4, 3601, u16::MAX] {
            assert!(!timeout_valid(seconds));
        }
    }
    #[test]
    fn performance_auto_requires_profile_readback_for_d7_eight() {
        let perf = Some("performance");
        assert!(Control::Auto.matches_ec(8, "performance", perf));
        assert!(Control::Auto.matches_ec(2, "entertainment", None));
        assert!(!Control::Auto.matches_ec(8, "performance", None));
        assert!(!Control::Auto.matches_ec(8, "performance", Some("entertainment")));
        assert!(!Control::Auto.matches_ec(8, "quiet", perf));
        assert!(!Control::Auto.matches_ec(16, "performance", perf));
        assert!(!Control::Table.matches_ec(8, "performance", perf));
        assert!(!Control::Independent.matches_ec(8, "performance", perf));
    }
    #[test]
    fn rotation_uses_saved_names_in_order() {
        let mut c = Config::default();
        c.profiles
            .insert("副本".into(), c.profiles["performance"].clone());
        let names = ["performance", "removed", "副本", "performance", "quiet"].map(String::from);
        assert_eq!(next_profile(&c, "performance", &names).unwrap(), "副本");
        assert_eq!(next_profile(&c, "quiet", &names).unwrap(), "performance");
        assert_eq!(
            next_profile(&c, "power_saving", &names).unwrap(),
            "performance"
        );
        assert!(next_profile(&c, "quiet", &names[..2]).is_err());
    }
    #[test]
    fn gauge_uses_firmware_mode_not_custom_name() {
        assert_eq!(next_mode("performance", false), "entertainment");
        assert_eq!(next_mode("entertainment", false), "performance");
        assert_eq!(next_mode("quiet", false), "performance");
        assert_eq!(next_mode("performance", true), "quiet");
        assert_eq!(next_mode("quiet", true), "power_saving");
    }
    #[test]
    fn fn_full_then_auto_is_not_a_profile_edit() {
        assert_eq!(override_mode(Control::Slow, Some(16)), Some(Control::Full));
        assert_eq!(override_mode(Control::Slow, Some(2)), Some(Control::Auto));
        assert_eq!(override_mode(Control::Slow, Some(64)), None);
        assert_eq!(
            override_mode(Control::Independent, Some(16)),
            Some(Control::Full)
        );
        assert_eq!(override_mode(Control::Independent, Some(2)), None);
        assert_eq!(override_mode(Control::Table, Some(8)), None);
        assert_eq!(override_mode(Control::Slow, None), None);
    }
    #[test]
    fn saving_other_profiles_does_not_touch_ec() {
        let mut old = Config {
            ac: "performance".into(),
            ..Default::default()
        };
        old.profiles.get_mut("performance").unwrap().fan = Control::Table;
        let mut c = old.clone();
        c.profiles.get_mut("entertainment").unwrap().fan = Control::Slow;
        c.battery = "quiet".into();
        c.profiles.get_mut("performance").unwrap().delay = 50;
        assert!(!Plan::new(&old, &c, "performance", true, true).apply);
        c.profiles.get_mut("performance").unwrap().ec_curve = Some([[60, 41, 80, 80]; 2]);
        assert!(Plan::new(&old, &c, "performance", true, true).apply);
    }
    #[test]
    fn bindings_respect_temporary_selection_and_deletion() {
        let mut old = Config {
            ac: "performance".into(),
            ..Default::default()
        };
        old.profiles
            .insert("custom".into(), old.profiles["performance"].clone());
        let mut c = old.clone();
        c.ac = "entertainment".into();
        assert!(Plan::new(&old, &c, "performance", true, true).apply);
        let plan = Plan::new(&old, &c, "custom", false, true);
        assert!(!plan.follow && !plan.apply && plan.next == "custom");
        c.profiles.remove("custom");
        let plan = Plan::new(&old, &c, "custom", false, true);
        assert!(plan.follow && plan.apply && plan.next == "entertainment");
    }
}
