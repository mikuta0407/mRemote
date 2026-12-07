import CoreVideo
import Foundation
import RemoteDesktopCore
import SessionCore

/// Puts the Mac's displays side by side in one BGRA desktop, the frame the
/// rest of mRemote draws, exactly as an RDP session's spanning desktop.
///
/// Each display's frames arrive whole (a pixel buffer per frame) with the
/// damage since the last; only the damage is copied into the composite,
/// which is then handed to the frame store like an RDP framebuffer.
@available(iOS 26.0, macCatalyst 26.0, *)
final class ScreenSharingCompositor: @unchecked Sendable {
    private let lock = NSLock()
    private let store: LatestDesktopFrameStore
    private let geometry: ScreenSharingGeometry
    private var generation: SessionGeneration
    private var width = 0
    private var height = 0
    private var pixels = Data()
    private var surfaceGeneration: UInt64 = 0
    private var frameID: UInt64 = 0
    private(set) var droppedFrames = 0

    init(store: LatestDesktopFrameStore, geometry: ScreenSharingGeometry, generation: SessionGeneration) {
        self.store = store
        self.geometry = geometry
        self.generation = generation
    }

    func setGeneration(_ generation: SessionGeneration) {
        lock.withLock { self.generation = generation }
    }

    /// A new layout: a new, black surface when the size changed.
    func apply(_ layout: DesktopLayout) {
        let size = geometry.apply(layout)
        lock.withLock {
            guard size.width != width || size.height != height else { return }
            width = size.width
            height = size.height
            pixels = Data(count: max(0, width * height * 4))
            surfaceGeneration += 1
        }
    }

    func receive(_ frame: DisplayFrame) {
        guard let placement = geometry.placement(of: frame.display) else { return }
        lock.lock()
        defer { lock.unlock() }
        guard width > 0, height > 0 else { return }
        var dirty: [SessionCore.PixelRect] = []
        let copied: Bool = frame.surface.withUnsafeBuffer { buffer in
            guard CVPixelBufferGetPixelFormatType(buffer) == kCVPixelFormatType_32BGRA,
                  CVPixelBufferLockBaseAddress(buffer, .readOnly) == kCVReturnSuccess else { return false }
            defer { CVPixelBufferUnlockBaseAddress(buffer, .readOnly) }
            guard let base = CVPixelBufferGetBaseAddress(buffer) else { return false }
            let sourceWidth = min(CVPixelBufferGetWidth(buffer), placement.rect.width)
            let sourceHeight = min(CVPixelBufferGetHeight(buffer), placement.rect.height)
            let sourceStride = CVPixelBufferGetBytesPerRow(buffer)
            let stride = width * 4
            let rectangles = frame.damage.isEmpty
                ? [RemoteDesktopCore.PixelRect(x: 0, y: 0, width: sourceWidth, height: sourceHeight)]
                : frame.damage.rectangles
            pixels.withUnsafeMutableBytes { destination in
                guard let target = destination.baseAddress else { return }
                for damaged in rectangles {
                    // Inside the buffer, and inside the display's place.
                    let x0 = max(0, damaged.x), y0 = max(0, damaged.y)
                    let x1 = min(sourceWidth, damaged.x + damaged.width)
                    let y1 = min(sourceHeight, damaged.y + damaged.height)
                    let dx = placement.rect.x + x0, dy = placement.rect.y + y0
                    let columns = min(x1, width - placement.rect.x) - x0
                    let rows = min(y1, height - placement.rect.y) - y0
                    guard columns > 0, rows > 0, dx >= 0, dy >= 0 else { continue }
                    for row in 0..<rows {
                        memcpy(target + (dy + row) * stride + dx * 4,
                               base + (y0 + row) * sourceStride + x0 * 4,
                               columns * 4)
                    }
                    dirty.append(SessionCore.PixelRect(x: dx, y: dy, width: columns, height: rows))
                }
            }
            return true
        }
        guard copied else {
            droppedFrames += 1
            return
        }
        guard !dirty.isEmpty else { return }
        frameID += 1
        // Too many pieces for the renderer's limit: one rectangle around them.
        if dirty.count > 64 {
            dirty = [dirty.dropFirst().reduce(dirty[0]) { $0.union($1) }]
        }
        store.submit(DesktopFrame(
            width: width, height: height, bytesPerRow: width * 4, pixels: pixels,
            dirtyRectangles: dirty, generation: generation,
            surfaceGeneration: surfaceGeneration, frameID: frameID))
    }
}
