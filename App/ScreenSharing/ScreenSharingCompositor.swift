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
    /// One display filling the desktop: its pictures go to the renderer as
    /// they are (`DesktopSurface`), copied on the GPU; nothing is composited.
    private var passesThrough = false
    /// The last picture passed through, kept so that the composite can be
    /// brought up to date if the layout stops allowing it.
    private var lastPassedSurface: CVPixelBuffer?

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
        let live = layout.displays.filter { $0.state != .unavailable }
        let single = live.count == 1
        lock.withLock {
            if size.width != width || size.height != height {
                width = size.width
                height = size.height
                pixels = Data(count: max(0, width * height * 4))
                surfaceGeneration += 1
                lastPassedSurface = nil
            }
            if passesThrough && !single, let last = lastPassedSurface {
                // Back to compositing: start from the picture last shown.
                copyWhole(last, at: (0, 0))
                surfaceGeneration += 1
            }
            passesThrough = single
        }
    }

    private func copyWhole(_ buffer: CVPixelBuffer, at origin: (x: Int, y: Int)) {
        guard CVPixelBufferLockBaseAddress(buffer, .readOnly) == kCVReturnSuccess else { return }
        defer { CVPixelBufferUnlockBaseAddress(buffer, .readOnly) }
        guard let base = CVPixelBufferGetBaseAddress(buffer) else { return }
        let columns = min(CVPixelBufferGetWidth(buffer), width - origin.x)
        let rows = min(CVPixelBufferGetHeight(buffer), height - origin.y)
        let sourceStride = CVPixelBufferGetBytesPerRow(buffer)
        guard columns > 0, rows > 0 else { return }
        pixels.withUnsafeMutableBytes { destination in
            guard let target = destination.baseAddress else { return }
            for row in 0..<rows {
                memcpy(target + (origin.y + row) * width * 4 + origin.x * 4, base + row * sourceStride, columns * 4)
            }
        }
    }

    func receive(_ frame: DisplayFrame) {
        guard let placement = geometry.placement(of: frame.display) else { return }
        lock.lock()
        defer { lock.unlock() }
        guard width > 0, height > 0 else { return }
        if passesThrough, placement.rect.x == 0, placement.rect.y == 0, passThrough(frame) { return }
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

    /// Called with the lock held. False when the picture cannot go as it is
    /// (not an IOSurface, another size): it is composited instead.
    private func passThrough(_ frame: DisplayFrame) -> Bool {
        let surface: DesktopSurface? = frame.surface.withUnsafeBuffer { buffer in
            CVPixelBufferGetWidth(buffer) == width && CVPixelBufferGetHeight(buffer) == height
                ? DesktopSurface(buffer) : nil
        }
        guard let surface else { return false }
        lastPassedSurface = surface.pixelBuffer
        let full = [SessionCore.PixelRect(x: 0, y: 0, width: width, height: height)]
        var dirty = frame.damage.isEmpty ? full : frame.damage.rectangles.map {
            SessionCore.PixelRect(x: $0.x, y: $0.y, width: $0.width, height: $0.height)
        }
        if dirty.count > 64 { dirty = full }
        frameID += 1
        store.submit(DesktopFrame(
            width: width, height: height, bytesPerRow: width * 4, pixels: Data(),
            dirtyRectangles: dirty, generation: generation,
            surfaceGeneration: surfaceGeneration, frameID: frameID, surface: surface))
        return true
    }
}
