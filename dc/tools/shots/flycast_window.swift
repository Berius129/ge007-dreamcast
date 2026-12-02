// Prints the window number of Flycast's main window (for screencapture -l), or nothing.
// All windows, not only those on screen: it is found even when another window covers it.
import CoreGraphics
let list = CGWindowListCopyWindowInfo([.optionAll], kCGNullWindowID) as? [[String: Any]] ?? []
var best: (Int, Double) = (0, 0)
for w in list {
    guard let owner = w[kCGWindowOwnerName as String] as? String, owner == "Flycast",
          let num = w[kCGWindowNumber as String] as? Int,
          let layer = w[kCGWindowLayer as String] as? Int, layer == 0,
          let b = w[kCGWindowBounds as String] as? [String: Double] else { continue }
    let area = (b["Width"] ?? 0) * (b["Height"] ?? 0)
    if area > best.1 { best = (num, area) }
}
if best.0 != 0 { print(best.0) }
