// S2Arm 应用图标：从定稿原图 AppIcon-source.jpg（浅色底上的深色金属圆角方块 + 玻璃 S + 柔和投影）出三张。
//   AppIcon-1024.png        方块里面的深色区域铺满 1024（裁掉外描边）：应用内品牌图标（自己按连续圆角裁）、网站
//   AppIcon-iOS.png         同上，512：iPhone 图标（系统自动裁圆角，所以不能带外描边和投影，否则裁出双层边）
//   AppIcon-macOS-1024.png  抠掉浅色底、保留圆角主体和投影的透明图，主体缩到 824 / 1024 居中（macOS 图标网格）：
//                           Mac icns（make_icns.sh）、Windows / Linux 的 S2Arm.ico（make_ico.py）、Linux 窗口与桌面图标。
//                           不会给图标套形状的系统（旧版启动台、Windows、Linux）原样显示它，满版直角图在那里是一块方贴图
// 抠图：从四边泛洪只走亮度 > 0.55 的像素 = 主体外（深色方块边框把亮的 S 围在里面，泛洪进不去）；主体内全不透明、保留原色；
//   主体外按「黑投影叠在底色上」反算 α = 1 - 最暗通道 / 底色（底色取四角 40×40 平均），预乘颜色为 0。
// 用法：cd launchers/macos/Branding && swift make_app_icons.swift AppIcon-source.jpg .
import AppKit
let a = CommandLine.arguments
guard a.count == 3 else { fatalError("用法：swift make_app_icons.swift <原图> <输出目录>") }
let img = NSImage(contentsOfFile: a[1])!.cgImage(forProposedRect: nil, context: nil, hints: nil)!
let dir = URL(fileURLWithPath: a[2])
let W = img.width, H = img.height, cs = CGColorSpace(name: CGColorSpace.sRGB)!
let info = CGImageAlphaInfo.premultipliedLast.rawValue
var px = [UInt8](repeating: 0, count: W * H * 4)
CGContext(data: &px, width: W, height: H, bitsPerComponent: 8, bytesPerRow: W * 4, space: cs, bitmapInfo: info)!
  .draw(img, in: CGRect(x: 0, y: 0, width: W, height: H))
func lum(_ i: Int) -> Double { (0.299 * Double(px[i * 4]) + 0.587 * Double(px[i * 4 + 1]) + 0.114 * Double(px[i * 4 + 2])) / 255 }
var sum = 0.0, cnt = 0.0
for (x0, y0) in [(0, 0), (W - 40, 0), (0, H - 40), (W - 40, H - 40)] {
  for y in y0..<y0 + 40 { for x in x0..<x0 + 40 { sum += lum(y * W + x); cnt += 1 } } }
let bg = sum / cnt
var outside = [Bool](repeating: false, count: W * H), stack: [Int] = []
for x in 0..<W { stack += [x, (H - 1) * W + x] }; for y in 0..<H { stack += [y * W, y * W + W - 1] }
while let i = stack.popLast() {
  if outside[i] || lum(i) < 0.55 { continue }
  outside[i] = true; let x = i % W, y = i / W
  if x > 0 { stack.append(i - 1) }; if x < W - 1 { stack.append(i + 1) }
  if y > 0 { stack.append(i - W) }; if y < H - 1 { stack.append(i + W) }
}
var minX = W, maxX = -1, minY = H, maxY = -1
for y in 0..<H { for x in 0..<W where !outside[y * W + x] { minX = min(minX, x); maxX = max(maxX, x); minY = min(minY, y); maxY = max(maxY, y) } }
precondition(maxX > minX && maxY > minY, "没找到主体")
print("底色亮度 \(String(format: "%.3f", bg))，主体 \(maxX - minX + 1)×\(maxY - minY + 1)（原图 \(W)×\(H)）")
func save(_ ctx: CGContext, _ name: String) {
  try! NSBitmapImageRep(cgImage: ctx.makeImage()!).representation(using: .png, properties: [:])!.write(to: dir.appendingPathComponent(name))
}
// 透明版
var o = [UInt8](repeating: 0, count: W * H * 4)
for i in 0..<(W * H) {
  if !outside[i] { o[i * 4] = px[i * 4]; o[i * 4 + 1] = px[i * 4 + 1]; o[i * 4 + 2] = px[i * 4 + 2]; o[i * 4 + 3] = 255; continue }
  let al = 1 - Double(min(px[i * 4], px[i * 4 + 1], px[i * 4 + 2])) / 255 / bg
  o[i * 4 + 3] = al < 0.02 ? 0 : UInt8(min(255, al * 255))
}
let cut = CGContext(data: &o, width: W, height: H, bitsPerComponent: 8, bytesPerRow: W * 4, space: cs, bitmapInfo: info)!.makeImage()!
let k = 824 / Double(maxX - minX + 1), cx = Double(minX + maxX + 1) / 2, cy = Double(minY + maxY + 1) / 2
let mac = CGContext(data: nil, width: 1024, height: 1024, bitsPerComponent: 8, bytesPerRow: 0, space: cs, bitmapInfo: info)!
mac.interpolationQuality = .high
mac.draw(cut, in: CGRect(x: 512 - cx * k, y: 512 - (Double(H) - cy) * k, width: Double(W) * k, height: Double(H) * k))
save(mac, "AppIcon-macOS-1024.png")
// 满版：主体内缩 70 / 866（约 8%）裁掉外描边和圆角外的部分
let ins = Int((Double(maxX - minX + 1) * 70 / 866).rounded())
let inner = img.cropping(to: CGRect(x: minX + ins, y: minY + ins, width: maxX - minX + 1 - 2 * ins, height: maxY - minY + 1 - 2 * ins))!
for (side, name) in [(1024, "AppIcon-1024.png"), (512, "AppIcon-iOS.png")] {
  let c = CGContext(data: nil, width: side, height: side, bitsPerComponent: 8, bytesPerRow: 0, space: cs,
                    bitmapInfo: CGImageAlphaInfo.noneSkipLast.rawValue)!
  c.interpolationQuality = .high; c.draw(inner, in: CGRect(x: 0, y: 0, width: side, height: side)); save(c, name)
}
