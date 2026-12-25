// S2Arm：补丁「本机 anisette provider 失败不再静默吞错、写日志后回落远端」的控制流检查
// （tools/plumesign_build.py 编之前跑）。本补丁只加可观测的日志、不改返回行为，所以这里做
// 静态控制流检查：读打补丁后的 omnisette lib.rs，核 get_anisette_headers_provider 里本机
// provider 失败处改成 match 并用 log::warn 记原因、选用本机时 log::info，而不是旧的
// `if let Ok(ssc_anisette_headers_provider) { return }` 静默回落。
// 负对照（旧代码 / 补丁没生效）：该函数体里没有 log::warn、仍是 if let Ok 吞错 → 断言失败 → 红。
use std::fs;

fn main() {
    // cargo run 的工作目录是上游源码根（plumesign_build.py check() 里 cwd=src）
    let src = fs::read_to_string("3rdparty/omnisette/src/lib.rs")
        .expect("读 3rdparty/omnisette/src/lib.rs 失败");

    // 取 get_anisette_headers_provider 的函数体：从它起到下一个 get_ssc_anisette_headers_provider
    let start = src
        .find("pub fn get_anisette_headers_provider")
        .expect("找不到 get_anisette_headers_provider");
    let after = &src[start..];
    let end = after
        .find("pub fn get_ssc_anisette_headers_provider")
        .expect("找不到 get_ssc_anisette_headers_provider（函数边界）");
    let body = &after[..end];

    // ① 本机 provider 失败处必须记一条 warn（原因），不能静默吞错
    assert!(
        body.contains("log::warn"),
        "get_anisette_headers_provider 本机 provider 失败处必须 log::warn 记原因，不能静默吞错回落"
    );
    // ② 不能再是旧的静默写法 `if let Ok(ssc_anisette_headers_provider) { return }`
    assert!(
        !body.contains("if let Ok(ssc_anisette_headers_provider)"),
        "不能再用 if let Ok 静默回落；应 match，Err 分支记日志后再回落远端"
    );
    // ③ 选用本机 provider 时记一条 info，便于诊断实际用了哪种源
    assert!(
        body.contains("log::info"),
        "选用本机 provider 时应 log::info，便于诊断用的是本机还是远端源"
    );

    println!("anisette 本机 provider 日志 3 项全过");
}
