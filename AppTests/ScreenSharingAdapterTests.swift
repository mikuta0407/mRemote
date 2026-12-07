import CoreVideo
import XCTest
import RemoteDesktopCore
import SessionCore
@testable import mRemote

/// docs/screen-sharing-design.md: what mRemote puts between its surface and
/// Marionette's session - the characters keys type, where a point lands
/// among the Mac's displays, and the composite desktop.
@available(iOS 26.0, macCatalyst 26.0, *)
final class ScreenSharingAdapterTests: XCTestCase {
    private final class Recorder: RemoteDesktopCore.InputSink, @unchecked Sendable {
        var events: [InputEvent] = []
        func send(_ event: InputEvent) { events.append(event) }
    }

    private func layout(_ displays: [(UInt32, RemoteDesktopCore.PixelRect)], generation: UInt64 = 1) -> DesktopLayout {
        DesktopLayout(generation: generation, displays: displays.map {
            RemoteDisplay(id: DisplayID($0.0), name: "d\($0.0)", kind: .physical, frameInDesktop: $0.1)
        })
    }

    func testAJISKeyTypesWhatItsKeycapSays() throws {
        let recorder = Recorder()
        let sink = ScreenSharingInputSink(geometry: ScreenSharingGeometry(), keyboardLayout: .japanese)
        sink.setTarget(recorder)
        recorder.events.removeAll()

        sink.send(KeyboardInput(usage: 0xE1, transition: .down))  // Shift
        sink.send(KeyboardInput(usage: 0x1F, transition: .down))  // 2
        sink.send(KeyboardInput(usage: 0x1F, transition: .up))
        sink.send(KeyboardInput(usage: 0xE1, transition: .up))
        sink.send(KeyboardInput(usage: 0x2F, transition: .down))  // @ on JIS, [ on US

        let typed = recorder.events.compactMap { event -> String? in
            guard case .key(let key) = event, key.phase == .down else { return nil }
            return key.characters
        }
        XCTAssertEqual(typed, ["\"", "@"])
    }

    func testAShortcutSendsTheKeyWithoutItsCharacters() throws {
        let recorder = Recorder()
        let sink = ScreenSharingInputSink(geometry: ScreenSharingGeometry(), keyboardLayout: .us)
        sink.setTarget(recorder)
        recorder.events.removeAll()
        sink.send(KeyboardInput(usage: 0xE3, transition: .down))  // Command
        sink.send(KeyboardInput(usage: 0x19, transition: .down))  // V
        guard case .key(let key)? = recorder.events.last else { return XCTFail("no key") }
        XCTAssertNil(key.characters)
        XCTAssertEqual(key.charactersIgnoringModifiers, "v")
        XCTAssertTrue(key.modifiers.hasCommand)
    }

    func testAPointLandsOnTheDisplayUnderIt() throws {
        let geometry = ScreenSharingGeometry()
        // A second display to the left of the main one, as macOS places it.
        let size = geometry.apply(layout([
            (1, .init(x: 0, y: 0, width: 1920, height: 1080)),
            (2, .init(x: -1280, y: 0, width: 1280, height: 800)),
        ], generation: 7))
        XCTAssertEqual(size.width, 3200)
        XCTAssertEqual(size.height, 1080)

        let left = try XCTUnwrap(geometry.locate(SessionCore.PixelPoint(x: 100, y: 100)))
        XCTAssertEqual(left.display, DisplayID(2))
        XCTAssertEqual(left.position, RemoteDesktopCore.PixelPoint(x: 100, y: 100))
        XCTAssertEqual(left.generation, 7)

        let right = try XCTUnwrap(geometry.locate(SessionCore.PixelPoint(x: 1300, y: 50)))
        XCTAssertEqual(right.display, DisplayID(1))
        XCTAssertEqual(right.position, RemoteDesktopCore.PixelPoint(x: 20, y: 50))

        // Below the shorter display: the nearest one, clamped.
        let below = try XCTUnwrap(geometry.locate(SessionCore.PixelPoint(x: 10, y: 1000)))
        XCTAssertEqual(below.display, DisplayID(2))
        XCTAssertEqual(below.position.y, 799)
    }

    func testOnlyTheDamageIsCopiedIntoTheDisplaysPlace() throws {
        let store = LatestDesktopFrameStore()
        let geometry = ScreenSharingGeometry()
        let compositor = ScreenSharingCompositor(store: store, geometry: geometry, generation: SessionGeneration())
        compositor.apply(layout([
            (1, .init(x: 0, y: 0, width: 4, height: 2)),
            (2, .init(x: 4, y: 0, width: 4, height: 2)),
        ]))

        var buffer: CVPixelBuffer?
        CVPixelBufferCreate(nil, 4, 2, kCVPixelFormatType_32BGRA, nil, &buffer)
        let pixels = try XCTUnwrap(buffer)
        CVPixelBufferLockBaseAddress(pixels, [])
        let base = try XCTUnwrap(CVPixelBufferGetBaseAddress(pixels)).assumingMemoryBound(to: UInt8.self)
        let stride = CVPixelBufferGetBytesPerRow(pixels)
        for row in 0..<2 { for column in 0..<4 { for byte in 0..<4 { base[row * stride + column * 4 + byte] = 0xAA } } }
        CVPixelBufferUnlockBaseAddress(pixels, [])

        var damage = DamageRegion()
        damage.add(.init(x: 1, y: 1, width: 1, height: 1))
        compositor.receive(DisplayFrame(
            display: DisplayID(2), surface: CVReadOnlyPixelBuffer(unsafeBuffer: pixels),
            pixelSize: PixelSize(width: 4, height: 2), damage: damage, layoutGeneration: 1))

        let frame = try XCTUnwrap(store.consume())
        XCTAssertEqual(frame.width, 8)
        XCTAssertEqual(frame.dirtyRectangles, [SessionCore.PixelRect(x: 5, y: 1, width: 1, height: 1)])
        let painted = frame.pixels.enumerated().filter { $0.element == 0xAA }.map { $0.offset / 4 }
        XCTAssertEqual(Set(painted), [1 * 8 + 5], "one pixel, at (5, 1) of the composite")
    }

    func testOneDisplaysPicturesGoToTheGPUAsTheyAre() throws {
        let store = LatestDesktopFrameStore()
        let geometry = ScreenSharingGeometry()
        let compositor = ScreenSharingCompositor(store: store, geometry: geometry, generation: SessionGeneration())
        compositor.apply(layout([(1, .init(x: 0, y: 0, width: 8, height: 4))]))

        var buffer: CVPixelBuffer?
        let attributes = [kCVPixelBufferIOSurfacePropertiesKey as String: [String: Any]()] as CFDictionary
        CVPixelBufferCreate(nil, 8, 4, kCVPixelFormatType_32BGRA, attributes, &buffer)
        let pixels = try XCTUnwrap(buffer)
        let identity = ObjectIdentifier(pixels)
        var damage = DamageRegion()
        damage.add(.init(x: 2, y: 1, width: 3, height: 2))
        compositor.receive(DisplayFrame(
            display: DisplayID(1), surface: CVReadOnlyPixelBuffer(unsafeBuffer: pixels),
            pixelSize: PixelSize(width: 8, height: 4), damage: damage, layoutGeneration: 1))

        let frame = try XCTUnwrap(store.consume())
        XCTAssertEqual(frame.surface.map { ObjectIdentifier($0.pixelBuffer) }, identity, "the decoder's own buffer, not a copy")
        XCTAssertTrue(frame.pixels.isEmpty)
        XCTAssertEqual(frame.dirtyRectangles, [SessionCore.PixelRect(x: 2, y: 1, width: 3, height: 2)])
        XCTAssertNoThrow(try DesktopFrameValidator.validate(frame))
    }

    func testASwipeFollowingTheFingersEndsAsItsShortcut() {
        let recorder = Recorder()
        let geometry = ScreenSharingGeometry()
        _ = geometry.apply(layout([(1, .init(x: 0, y: 0, width: 100, height: 100))]))
        let sink = ScreenSharingInputSink(geometry: geometry, keyboardLayout: .us)
        sink.setTarget(recorder)
        recorder.events.removeAll()
        sink.send(macGesture: MacGestureInput(kind: .dockHorizontal, phase: .began, value: 0.1))
        sink.send(macGesture: MacGestureInput(kind: .dockHorizontal, phase: .ended, value: 0.6))
        let keys = recorder.events.compactMap { event -> String? in
            guard case .key(let key) = event, let code = key.key else { return nil }
            return "\(key.phase == .down ? "+" : "-")\(String(code.rawValue, radix: 16))"
        }
        XCTAssertEqual(keys, ["+e0", "+4f", "-4f", "-e0"], "fingers left: ⌃→, the Space to the right")
    }
}

