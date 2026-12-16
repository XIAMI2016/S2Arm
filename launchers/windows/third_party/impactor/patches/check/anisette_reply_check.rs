// S2Arm：补丁 0009「开通各步苹果回错误页时记原文、重试」的检查（tools/plumesign_build.py 编之前跑）。
// #3024：苹果偶尔对 startMachineProvisioning 回错误页（HTML 或一句纯文本），plist 读法报 ExpectedEndOfEventStream { found: String }，
// 整次登录中止、状态码和原文都没记。核（期望手写）：
// ① 合法回复取出要的字段（开始开通 Response/spim；lookup 两个网址）
// ② 非 2xx：报状态码与正文开头，不解析
// ③ 200 但正文是 HTML / 纯文本：报「不是 plist」与正文开头（这正是玩家那条错误的来源）
// ④ 是 plist 但缺字段 / 字段不是字符串：报缺哪条路径，不再 unwrap 崩
// ⑤ 正文摘要至多 300 个字符；重试共 3 次，间隔 2 秒、4 秒
use omnisette::remote_anisette_v3::{APPLE_STEP_TRIES, apple_step_delay, apple_step_fields};

fn main() {
    let mut bad = Vec::new();
    let mut ok = |cond: bool, what: &str| { println!("{} {what}", if cond { "✓" } else { "✗" }); if !cond { bad.push(what.to_string()); } };
    let plist = |inner: &str| format!("<?xml version=\"1.0\" encoding=\"UTF-8\"?><plist version=\"1.0\"><dict>{inner}</dict></plist>");

    let start = plist("<key>Response</key><dict><key>spim</key><string>c3BpbQ==</string></dict>");
    ok(apple_step_fields("start", 200, &start, &[&["Response", "spim"]]) == Ok(vec!["c3BpbQ==".to_string()]), "① 开始开通回复取出 Response/spim");
    let lookup = plist("<key>urls</key><dict><key>midStartProvisioning</key><string>https://a/start</string><key>midFinishProvisioning</key><string>https://a/finish</string></dict>");
    ok(apple_step_fields("lookup", 200, &lookup, &[&["urls", "midStartProvisioning"], &["urls", "midFinishProvisioning"]])
        == Ok(vec!["https://a/start".to_string(), "https://a/finish".to_string()]), "① lookup 取出两个网址，顺序同路径");

    let html = "<html><head><title>503 Service Unavailable</title></head><body>busy</body></html>";
    let e = apple_step_fields("start", 503, html, &[&["Response", "spim"]]).unwrap_err();
    ok(e.contains("HTTP 503") && e.contains("503 Service Unavailable") && !e.contains("not a plist"), "② 503：报状态码与正文开头，不去解析");

    let e = apple_step_fields("start", 200, html, &[&["Response", "spim"]]).unwrap_err();
    ok(e.contains("HTTP 200") && e.contains("not a plist") && e.contains("ExpectedEndOfEventStream") && e.contains("<html>"), "③ 200 + HTML：报不是 plist（原错误名）与正文开头");
    let e = apple_step_fields("start", 200, "Service Unavailable", &[&["Response", "spim"]]).unwrap_err();
    ok(e.contains("not a plist") && e.contains("Service Unavailable"), "③ 200 + 两个词的纯文本：同样报不是 plist");

    let e = apple_step_fields("start", 200, &plist("<key>Status</key><dict><key>ec</key><integer>-1</integer></dict>"), &[&["Response", "spim"]]).unwrap_err();
    ok(e.contains("no Response/spim") && e.contains("Status"), "④ plist 缺 Response/spim：报缺哪条路径（原先 unwrap 崩）");
    let e = apple_step_fields("start", 200, &plist("<key>Response</key><dict><key>spim</key><integer>3</integer></dict>"), &[&["Response", "spim"]]).unwrap_err();
    ok(e.contains("Response/spim is not a string"), "④ 字段不是字符串：报出来");
    let e = apple_step_fields("lookup", 200, "Unauthorized", &[&["urls", "midStartProvisioning"]]).unwrap_err();
    ok(e.contains("no urls/midStartProvisioning"), "④ 单个词（读成字符串、不是字典）：报缺路径");

    let long = "x".repeat(1000);
    let e = apple_step_fields("start", 500, &long, &[&["Response", "spim"]]).unwrap_err();
    ok(e.matches('x').count() == 300, "⑤ 正文摘要至多 300 个字符");
    ok(APPLE_STEP_TRIES == 3 && apple_step_delay(1).as_secs() == 2 && apple_step_delay(2).as_secs() == 4, "⑤ 共 3 次，间隔 2 秒、4 秒");

    if bad.is_empty() { println!("anisette_reply_check：全过"); } else { println!("anisette_reply_check：{} 项不过", bad.len()); std::process::exit(1); }
}
