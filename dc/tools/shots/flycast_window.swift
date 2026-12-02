// Prints the window number of Flycast's main window (for screencapture -l), or nothing.
import CoreGraphics
let list = CGWindowListCopyWindowInfo([.optionOnScreenOnly], kCGNullWindowID) as? [[String: Any]] ?? []
var best: (Int, Double) = (0, 0)
for w in list {
    guard let owner = w[kCGWindowOwnerName as String] as? String, owner == "Flycast",
          let num = w[kCGWindowNumber as String] as? Int,
          let b = w[kCGWindowBounds as String] as? [String: Double] else { continue }
    let area = (b["Width"] ?? 0) * (b["Height"] ?? 0)
    if area > best.1 { best = (num, area) }
}
if best.0 != 0 { print(best.0) }
