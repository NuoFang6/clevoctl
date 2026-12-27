use crate::Result;
use serde_json::{Value, json};
use std::time::{SystemTime, UNIX_EPOCH};

pub fn temperature(data: &Value, key: &str, now: u64) -> Option<u64> {
    let t = &data[key]["temp"];
    let age = now.checked_sub(t["timestamp"]["value"].as_u64()?)?;
    let value = t["data"].as_u64()?;
    (age <= 5000 && (1..=115).contains(&value)).then_some(value)
}

pub fn temperatures(data: &Value) -> [Option<u64>; 2] {
    let now = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .unwrap_or_default()
        .as_millis() as u64;
    ["cpu", "gpu1"].map(|k| temperature(data, k, now))
}

fn interpolate(table: &Value, t: u64) -> Result<u64> {
    let mut points = Vec::new();
    for p in table.as_array().ok_or("没有自定义风扇曲线")? {
        let x = p["temp"].as_u64().ok_or("无效温度节点")?;
        let y = p["speed"].as_u64().ok_or("无效转速节点")?;
        if x > 115 || y > 100 || points.last().is_some_and(|&(prev, _)| prev >= x) {
            return Err("曲线越界或温度节点未递增".into());
        }
        points.push((x, y));
    }
    if points.len() < 2 {
        return Err("缺少曲线节点".into());
    }
    if t <= points[0].0 {
        return Ok(points[0].1);
    }
    for pair in points.windows(2) {
        let ((a, b), (c, d)) = (pair[0], pair[1]);
        if t <= c {
            return Ok(((c - t) * b + (t - a) * d + (c - a) / 2) / (c - a));
        }
    }
    Ok(points.last().unwrap().1)
}

fn demand(table: &Value, t: u64) -> Result<u64> {
    if !(1..=115).contains(&t) {
        return Err("温度超出模拟范围 1–115°C".into());
    }
    let floor = match t {
        95.. => 100,
        90.. => 40,
        80.. => 30,
        _ => 0,
    };
    let duty = interpolate(table, t)?.max(floor);
    Ok(if duty == 0 { 0 } else { duty.max(20) })
}

pub fn preview(profile: &Value, cpu: u64, gpu: u64, package: u64) -> Result<Value> {
    if profile["fan"]["fanProfile"] != "Custom" {
        return Err("当前 TCC 方案不是 Custom".into());
    }
    let curve = &profile["fan"]["customFanCurve"];
    let a = demand(&curve["tableCPU"], cpu)?;
    let b = demand(&curve["tableGPU"], gpu)?;
    let coupling = [
        profile["coupling"][0].as_u64().unwrap_or(85) as u8,
        profile["coupling"][1].as_u64().unwrap_or(35) as u8,
    ];
    let linked = if cpu.max(gpu) >= 95 {
        [100, 100]
    } else {
        crate::policy::assisted_duty([a as u8, b as u8], gpu as u8, package as u8, coupling)
            .map(u64::from)
    };
    Ok(
        json!({"simulation_only":true,"profile":profile["name"],"temp_c":[cpu,gpu],"independent_pct":[a,b],"cross_pct":linked}),
    )
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn reject_stale_and_absent() {
        let data = json!({"cpu":{"temp":{"timestamp":{"value":100},"data":62}}});
        assert_eq!(temperature(&data, "cpu", 110), Some(62));
        assert_eq!(temperature(&data, "cpu", 5200), None);
        assert_eq!(temperature(&data, "gpu1", 110), None);
        assert_eq!(temperature(&data, "cpu", 99), None);
    }
    #[test]
    fn interpolation_and_limits() {
        let t = json!([{"temp":30,"speed":0},{"temp":70,"speed":50}]);
        assert_eq!(demand(&t, 20).unwrap(), 0);
        assert_eq!(demand(&t, 31).unwrap(), 20);
        assert_eq!(demand(&t, 50).unwrap(), 25);
        assert_eq!(demand(&t, 95).unwrap(), 100);
        assert!(demand(&t, 0).is_err());
    }
    #[test]
    fn reject_invalid_curve() {
        assert!(interpolate(&json!([{"temp":30,"speed":0},{"temp":30,"speed":50}]), 30).is_err());
    }
    #[test]
    fn modes() {
        let t = json!([{"temp":30,"speed":0},{"temp":70,"speed":60}]);
        let p = json!({"fan":{"fanProfile":"Custom","customFanCurve":{"tableCPU":t,"tableGPU":t}}});
        let v = preview(&p, 70, 30, 70).unwrap();
        assert_eq!(v["cross_pct"], json!([60, 0]));
        assert_eq!(
            preview(&p, 30, 96, 90).unwrap()["cross_pct"],
            json!([100, 100])
        );
    }
}
