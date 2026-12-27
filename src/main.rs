mod devices;
mod discharge;
mod ec;
mod eco;
mod gpu;
mod offsets;
mod policy;
mod service;
use service::{Request, client};
mod fan;
mod hardware;
mod tcc;
use serde_json::{Value, json};
use std::{env, process::ExitCode};
type Result<T> = std::result::Result<T, Box<dyn std::error::Error>>;

const HELP: &str = "clevoctl · 神舟 CV15S
  status [--json]                 概览（默认）
  offset CORE MEMORY | offset off   设备偏移，仅本次插电性能档有效
  capabilities | ec | gpu         能力、EC 回读、独显诊断
  battery-protection on | off     离电压降自动切省电，触发后仅接电解锁
  profile list [--json]           列出方案
  profile set <方案>               临时切换
  profile follow | cycle | toggle  恢复联动、四档轮换或娱乐/性能切换
  config show | config default    导出当前或基础 JSON 配置
  config apply FILE               仅导入方案，- 表示标准输入
  fan auto | fan resume | fan preview [CPU GPU] 交还、恢复方案散热或预演目标
  charge standard|custom          标准充电 / 启用存储的阈值
  charge START END                设置并启用阈值
  keyboard-timeout SECONDS        原厂背光闲置熄灭，5–3600 秒，0 关闭
  color R G B                     单区 RGB，不改 KDE 亮度
  camera on|off                   摄像头开关";

fn system_battery() -> Option<String> {
    let output = std::process::Command::new("/usr/bin/busctl")
        .args([
            "--timeout=1s",
            "get-property",
            "org.freedesktop.UPower",
            "/org/freedesktop/UPower/devices/battery_BAT0",
            "org.freedesktop.UPower.Device",
            "Percentage",
            "TimeToEmpty",
            "TimeToFull",
        ])
        .output()
        .ok()?;
    if !output.status.success() {
        return None;
    }
    let text = std::str::from_utf8(&output.stdout).ok()?;
    let mut fields = text.lines().map(|line| line.split_whitespace().nth(1));
    let pct = fields.next()??.parse::<f64>().ok()?;
    let mut result = format!("系统余量  {pct:.0}%");
    for label in ["剩余", "充满"] {
        let secs = fields.next()??.parse::<u64>().ok()?;
        if secs > 0 {
            let time = if secs < 60 {
                "不足 1".to_string()
            } else {
                format!("约 {}", secs / 60)
            };
            result.push_str(&format!("  ·  趋势{label}{time} 分钟"));
        }
    }
    Some(result)
}

fn status(machine: bool) -> Result<()> {
    let v = if native() {
        client(Request::Status)?
    } else {
        let mut v = hardware::snapshot();
        match tcc::active() {
            Ok(p) => {
                v["profile"] = p["name"].clone();
                v["odm_request"] = p["odmProfile"]["name"].clone();
            }
            Err(e) => v["tcc_error"] = json!(e.to_string()),
        }
        v["ec_temp_c"] = json!(fan::temperatures(&tcc::sensors().unwrap_or_default()));
        v
    };
    if machine {
        println!("{v}");
        return Ok(());
    }
    let show = |x: &Value| match x {
        Value::Null => "—".into(),
        Value::String(s) => s.clone(),
        _ => x.to_string(),
    };
    let f = |k: &str| show(&v[k]);
    let b = |k: &str| show(&v["battery"][k]);
    println!(
        "{} · BIOS {} · tuxedo_io {}",
        f("model"),
        f("bios"),
        f("tuxedo_io")
    );
    println!(
        "方案  {}  /  固件请求 {}  /  回读 {}",
        f("profile"),
        f("odm_request"),
        f("odm_readback")
    );
    if let Some(state) = v["battery_protection"].as_str() {
        let label = match state {
            "off" => "已关闭",
            "armed" => "已启用",
            _ => discharge::LOCKED,
        };
        println!("压降保护  {label}");
    }
    if v["low_battery_limits"] == true {
        println!("低电节能  CPU 最大性能 42% · Intel 核显上限 1050 MHz");
    }
    let ch = &v["ec"]["channels"];
    if ch[0]["rpm"].is_number() || ch[1]["rpm"].is_number() {
        println!(
            "转速  CPU {} RPM  /  GPU {} RPM",
            show(&ch[0]["rpm"]),
            show(&ch[1]["rpm"])
        );
    }
    println!(
        "CPU   {} °C  ·  PL1 {} W / PL2 {} W  ·  {}",
        f("cpu_c"),
        f("pl1_w"),
        f("pl2_w"),
        f("epp")
    );
    println!(
        "EC    CPU {} °C / GPU {} °C  ·  独显 {}",
        show(&v["ec_temp_c"][0]),
        show(&v["ec_temp_c"][1]),
        f("gpu_runtime")
    );
    if let Some(system) = system_battery() {
        println!("{system}");
    }
    println!(
        "固件  {}%  {}  ·  {}  ·  已存阈值 {}–{}% {}",
        b("capacity"),
        b("status"),
        b("mode"),
        b("start"),
        b("end"),
        if b("mode") == "Standard" {
            "（未启用）"
        } else {
            ""
        }
    );
    if let Some(e) = v["tcc_error"].as_str() {
        eprintln!("TCC: {e}")
    }
    if v["backend"] == "native" {
        println!("独立服务  风扇 {} · {}", f("fan"), f("power_note"));
        if !v["fault"].is_null() {
            eprintln!("保护：{}", f("fault"));
        }
    }
    Ok(())
}
fn native() -> bool {
    std::path::Path::new(service::SOCKET).exists()
}
fn native_list() -> Result<Value> {
    let c = client(Request::Config)?;
    let profiles = c["profiles"].as_object().ok_or("无方案")?;
    Ok(Value::Array(
        profiles
            .iter()
            .map(|(k, v)| json!({"name":k,"id":k,"odmProfile":{"name":v["mode"]}}))
            .collect(),
    ))
}
fn run() -> Result<()> {
    let args: Vec<_> = env::args().skip(1).collect();
    let refs: Vec<_> = args.iter().map(String::as_str).collect();
    let data = match refs.as_slice() {
        [] | ["status"] => {
            status(false)?;
            return Ok(());
        }
        ["status", "--json"] => {
            status(true)?;
            return Ok(());
        }
        ["--help" | "-h" | "help"] => {
            println!("{HELP}");
            return Ok(());
        }
        ["offset", "off"] => client(Request::Offset(None))?,
        ["offset", a, b] => client(Request::Offset(Some(policy::Offsets {
            enabled: true,
            core: a.parse()?,
            memory: b.parse()?,
        })))?,
        ["gpu"] => gpu::diagnose()?,
        ["profile", "rotate", "-"] => {
            client(Request::Rotate(serde_json::from_reader(std::io::stdin())?))?
        }
        ["battery-protection", "on"] => client(Request::BatteryProtection(true))?,
        ["battery-protection", "off"] => client(Request::BatteryProtection(false))?,
        ["profile", "cycle"] => client(Request::Cycle { all: true })?,
        ["profile", "toggle"] => client(Request::Cycle { all: false })?,
        ["daemon"] => return service::run(),
        ["recover"] if env::var_os("INVOCATION_ID").is_some() => return service::recover(),
        ["ec"] if native() => client(Request::Status)?["ec"].clone(),
        ["ec"] => ec::Ec::open()?.report()?,
        ["config", "default"] => json!(policy::Config::default()),
        ["config", "show"] => json!(policy::Config::decode(client(Request::Config)?)?),
        ["config", "review", "-"] => {
            client(Request::Review(serde_json::from_reader(std::io::stdin())?))?
        }
        ["config", "apply", file] => {
            let bytes = if *file == "-" {
                std::io::read_to_string(std::io::stdin())?
            } else {
                std::fs::read_to_string(file)?
            };
            let config = policy::Config::decode(serde_json::from_str(&bytes)?)?;
            client(Request::Save(config))?
        }
        ["profile", "follow"] => client(Request::Follow)?,
        ["fan", "auto"] => client(Request::Auto)?,
        ["fan", "resume"] => client(Request::Resume)?,
        ["camera", arg @ ("on" | "off")] => client(Request::Camera(*arg == "on"))?,
        ["keyboard-timeout", seconds] => client(Request::KeyboardTimeout(seconds.parse()?))?,
        ["indicator", a, b, c, r, g, blue] => client(Request::Indicator {
            expected: [a.parse()?, b.parse()?, c.parse()?],
            rgb: [r.parse()?, g.parse()?, blue.parse()?],
        })?,
        ["color", r, g, b] => client(Request::Color([r.parse()?, g.parse()?, b.parse()?]))?,
        ["charge", a, b] if native() => client(Request::Battery(Some([a.parse()?, b.parse()?])))?,
        ["charge", "standard"] if native() => client(Request::Battery(None))?,
        ["charge", "custom"] if native() => {
            let b = hardware::battery();
            client(Request::Battery(Some([
                b["start"].as_str().ok_or("缺少阈值")?.parse()?,
                b["end"].as_str().ok_or("缺少阈值")?.parse()?,
            ])))?
        }
        ["capabilities"] if native() => {
            let caps = ec::capabilities();
            json!({"backend":"native","modes":policy::MODES,"fan":caps["fan"],"min_manual_pct":policy::MIN_DUTY,"rpm":caps["rpm"],"slow_supported":caps["slow_supported"],"gpu_power_write":false,"charge_start":[40,50,60,70,80,95],"charge_end":[60,70,80,90,100]})
        }
        ["profile", "list"] | ["profile", "list", "--json"] if native() => native_list()?,
        ["profile", "set", name] if native() => client(Request::Select(name.to_string()))?,
        ["fan", "preview", a, b] if native() => client(Request::Preview([a.parse()?, b.parse()?]))?,
        ["fan", "preview"] if native() => {
            let v = client(Request::Status)?;
            client(Request::Preview(serde_json::from_value(
                v["ec_temp_c"].clone(),
            )?))?
        }
        ["capabilities"] => {
            tcc::active()?;
            tcc::capabilities()
        }
        ["profile", "list", "--json"] => json!(tcc::profiles()?),
        ["profile", "list"] => {
            let active = tcc::active()?;
            for p in tcc::profiles()? {
                println!(
                    "{} {}  {}  {}",
                    if active["id"] == p["id"] { "*" } else { " " },
                    p["name"],
                    p["odmProfile"]["name"],
                    p["id"]
                )
            }
            return Ok(());
        }
        ["profile", "set", name] => return tcc::select(name),
        ["charge", "standard"] => return tcc::charge("Standard"),
        ["charge", "custom"] => return tcc::charge("Custom"),
        ["fan", "preview"] => {
            let [Some(cpu), Some(gpu)] = fan::temperatures(&tcc::sensors()?) else {
                return Err("传感器缺失、无效或数据超过 5 秒，拒绝模拟".into());
            };
            fan::preview(
                &tcc::active()?,
                cpu,
                gpu,
                hardware::package_temp().ok_or("CPU 温度缺失")?.ceil() as u64,
            )?
        }
        ["fan", "preview", cpu, gpu] => fan::preview(
            &tcc::active()?,
            cpu.parse()?,
            gpu.parse()?,
            hardware::package_temp().ok_or("CPU 温度缺失")?.ceil() as u64,
        )?,
        _ => return Err(HELP.into()),
    };
    println!("{}", serde_json::to_string_pretty(&data)?);
    Ok(())
}
fn main() -> ExitCode {
    match run() {
        Ok(()) => ExitCode::SUCCESS,
        Err(e) => {
            eprintln!("clevoctl: {e}");
            ExitCode::FAILURE
        }
    }
}
