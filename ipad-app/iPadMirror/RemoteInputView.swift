import SwiftUI
import UIKit
import GameController

/// Captures iPadOS touch, hardware mouse/trackpad hover & scroll, GCMouse raw relative FPS aiming,
/// hardware keyboard (GCKeyboard), and on-screen software keyboard (UIKeyInput).
final class RemoteInputUIView: UIView, UIKeyInput {
    weak var connection: MirrorConnection?
    var videoWidth: Int = 1920
    var videoHeight: Int = 1080
    var fillScreen: Bool = false
    var inputEnabled: Bool = true
    var fpsMode: Bool = false {
        didSet {
            if fpsMode != oldValue {
                attachHardwareMouseHandler()
            }
        }
    }

    private var activeTouch: UITouch?
    private var lastTouchPoint: CGPoint?
    private var leftButtonDown = false
    private var keyboardObserver: NSObjectProtocol?
    private var mouseObserver: NSObjectProtocol?

    override var canBecomeFirstResponder: Bool { true }
    var hasText: Bool { true }

    var autocorrectionType: UITextAutocorrectionType = .no
    var autocapitalizationType: UITextAutocapitalizationType = .none
    var spellCheckingType: UITextSpellCheckingType = .no
    var smartQuotesType: UITextSmartQuotesType = .no
    var smartDashesType: UITextSmartDashesType = .no

    override init(frame: CGRect) {
        super.init(frame: frame)
        backgroundColor = .clear
        isMultipleTouchEnabled = true
        setupGestures()
        setupHardwareDevices()
    }

    required init?(coder: NSCoder) {
        fatalError("init(coder:) has not been implemented")
    }

    override func willMove(toWindow newWindow: UIWindow?) {
        super.willMove(toWindow: newWindow)
        if newWindow == nil {
            if let observer = keyboardObserver {
                NotificationCenter.default.removeObserver(observer)
                keyboardObserver = nil
            }
            if let observer = mouseObserver {
                NotificationCenter.default.removeObserver(observer)
                mouseObserver = nil
            }
            GCKeyboard.coalesced?.keyboardInput?.keyChangedHandler = nil
            detachHardwareMouseHandler()
        } else if keyboardObserver == nil {
            setupHardwareDevices()
        }
    }

    private func setupGestures() {
        let hover = UIHoverGestureRecognizer(target: self, action: #selector(handleHover(_:)))
        addGestureRecognizer(hover)

        let rightClick = UITapGestureRecognizer(target: self, action: #selector(handleRightClick(_:)))
        rightClick.buttonMaskRequired = .secondary
        addGestureRecognizer(rightClick)

        let twoFingerTap = UITapGestureRecognizer(target: self, action: #selector(handleRightClick(_:)))
        twoFingerTap.numberOfTouchesRequired = 2
        addGestureRecognizer(twoFingerTap)

        let scrollPan = UIPanGestureRecognizer(target: self, action: #selector(handleScroll(_:)))
        scrollPan.allowedScrollTypesMask = .all
        scrollPan.minimumNumberOfTouches = 2
        scrollPan.maximumNumberOfTouches = 2
        addGestureRecognizer(scrollPan)
    }

    private func setupHardwareDevices() {
        attachHardwareKeyboardHandler()
        attachHardwareMouseHandler()

        keyboardObserver = NotificationCenter.default.addObserver(
            forName: .GCKeyboardDidConnect,
            object: nil,
            queue: .main
        ) { [weak self] _ in
            self?.attachHardwareKeyboardHandler()
        }

        mouseObserver = NotificationCenter.default.addObserver(
            forName: .GCMouseDidConnect,
            object: nil,
            queue: .main
        ) { [weak self] _ in
            self?.attachHardwareMouseHandler()
        }
    }

    private func attachHardwareKeyboardHandler() {
        guard let kb = GCKeyboard.coalesced?.keyboardInput else { return }
        kb.keyChangedHandler = { [weak self] _, _, keyCode, pressed in
            guard let vk = Self.windowsVK(for: keyCode) else { return }
            Task { @MainActor [weak self] in
                guard let self, self.inputEnabled else { return }
                self.connection?.sendKeyEvent(vkCode: vk, isDown: pressed)
            }
        }
    }

    private func detachHardwareMouseHandler() {
        guard let mouse = GCMouse.coalesced?.mouseInput else { return }
        mouse.mouseMovedHandler = nil
        mouse.leftButton.pressedChangedHandler = nil
        mouse.rightButton?.pressedChangedHandler = nil
        mouse.middleButton?.pressedChangedHandler = nil
        mouse.scroll.valueChangedHandler = nil
    }

    private func attachHardwareMouseHandler() {
        guard let mouse = GCMouse.coalesced?.mouseInput else { return }
        guard fpsMode else {
            detachHardwareMouseHandler()
            return
        }

        // True raw hardware relative deltas (360-degree FPS aiming for PUBG, etc.)
        mouse.mouseMovedHandler = { [weak self] _, deltaX, deltaY in
            let dx = Int16(clamping: Int((deltaX * 1.5).rounded()))
            let dy = Int16(clamping: Int((-deltaY * 1.5).rounded()))
            guard dx != 0 || dy != 0 else { return }
            Task { @MainActor [weak self] in
                guard let self, self.inputEnabled, self.fpsMode else { return }
                self.connection?.sendMouseRelative(dx: dx, dy: dy)
            }
        }

        mouse.leftButton.pressedChangedHandler = { [weak self] _, _, pressed in
            Task { @MainActor [weak self] in
                guard let self, self.inputEnabled, self.fpsMode else { return }
                self.connection?.sendMouseButton(button: 0, isDown: pressed)
            }
        }

        mouse.rightButton?.pressedChangedHandler = { [weak self] _, _, pressed in
            Task { @MainActor [weak self] in
                guard let self, self.inputEnabled, self.fpsMode else { return }
                self.connection?.sendMouseButton(button: 1, isDown: pressed)
            }
        }

        mouse.middleButton?.pressedChangedHandler = { [weak self] _, _, pressed in
            Task { @MainActor [weak self] in
                guard let self, self.inputEnabled, self.fpsMode else { return }
                self.connection?.sendMouseButton(button: 2, isDown: pressed)
            }
        }

        mouse.scroll.valueChangedHandler = { [weak self] _, xValue, yValue in
            let dx = Int16(clamping: Int((xValue * 40.0).rounded()))
            let dy = Int16(clamping: Int((yValue * 40.0).rounded()))
            guard dx != 0 || dy != 0 else { return }
            Task { @MainActor [weak self] in
                guard let self, self.inputEnabled, self.fpsMode else { return }
                self.connection?.sendMouseWheel(deltaX: dx, deltaY: dy)
            }
        }
    }

    // MARK: - Software On-Screen Keyboard (UIKeyInput)

    func insertText(_ text: String) {
        guard inputEnabled else { return }
        if GCKeyboard.coalesced != nil { return }
        connection?.sendText(text)
    }

    func deleteBackward() {
        guard inputEnabled else { return }
        if GCKeyboard.coalesced != nil { return }
        connection?.sendKeyEvent(vkCode: 0x08, isDown: true)
        connection?.sendKeyEvent(vkCode: 0x08, isDown: false)
    }

    // MARK: - Pointer & Touch Coordinate Mapping

    private func normalizedCoords(for point: CGPoint) -> (UInt16, UInt16)? {
        guard bounds.width > 0, bounds.height > 0, videoWidth > 0, videoHeight > 0 else {
            return nil
        }

        let viewAspect = bounds.width / bounds.height
        let videoAspect = CGFloat(videoWidth) / CGFloat(videoHeight)

        let videoRect: CGRect
        if fillScreen {
            if videoAspect > viewAspect {
                let scaledW = bounds.height * videoAspect
                videoRect = CGRect(x: (bounds.width - scaledW) / 2, y: 0, width: scaledW, height: bounds.height)
            } else {
                let scaledH = bounds.width / videoAspect
                videoRect = CGRect(x: 0, y: (bounds.height - scaledH) / 2, width: bounds.width, height: scaledH)
            }
        } else {
            if videoAspect > viewAspect {
                let scaledH = bounds.width / videoAspect
                videoRect = CGRect(x: 0, y: (bounds.height - scaledH) / 2, width: bounds.width, height: scaledH)
            } else {
                let scaledW = bounds.height * videoAspect
                videoRect = CGRect(x: (bounds.width - scaledW) / 2, y: 0, width: scaledW, height: bounds.height)
            }
        }

        let nx = max(0.0, min(1.0, (point.x - videoRect.minX) / videoRect.width))
        let ny = max(0.0, min(1.0, (point.y - videoRect.minY) / videoRect.height))
        return (UInt16((nx * 65535.0).rounded()), UInt16((ny * 65535.0).rounded()))
    }

    @objc private func handleHover(_ gesture: UIHoverGestureRecognizer) {
        guard inputEnabled, !fpsMode else { return }
        if gesture.state == .began || gesture.state == .changed {
            let loc = gesture.location(in: self)
            if let (nx, ny) = normalizedCoords(for: loc) {
                connection?.sendMouseMove(normX: nx, normY: ny)
            }
        }
    }

    @objc private func handleRightClick(_ gesture: UITapGestureRecognizer) {
        guard inputEnabled, !fpsMode, gesture.state == .ended else { return }
        let loc = gesture.location(in: self)
        if let (nx, ny) = normalizedCoords(for: loc) {
            connection?.sendMouseMove(normX: nx, normY: ny)
            connection?.sendMouseButton(button: 1, isDown: true)
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.02) { [weak self] in
                self?.connection?.sendMouseButton(button: 1, isDown: false)
            }
        }
    }

    @objc private func handleScroll(_ gesture: UIPanGestureRecognizer) {
        guard inputEnabled, !fpsMode else { return }
        if gesture.state == .changed {
            let delta = gesture.translation(in: self)
            gesture.setTranslation(.zero, in: self)
            let dx = Int16(clamping: Int(delta.x * 3.0))
            let dy = Int16(clamping: Int(delta.y * 3.0))
            if dx != 0 || dy != 0 {
                connection?.sendMouseWheel(deltaX: dx, deltaY: dy)
            }
        }
    }

    override func touchesBegan(_ touches: Set<UITouch>, with event: UIEvent?) {
        guard inputEnabled else { return }
        if fpsMode && GCMouse.coalesced != nil {
            // Physical mouse is handled via GCMouse in FPS pointer-lock mode
            return
        }
        if let allCount = event?.allTouches?.count, allCount > 1 {
            if leftButtonDown {
                connection?.sendMouseButton(button: 0, isDown: false)
                leftButtonDown = false
            }
            activeTouch = nil
            lastTouchPoint = nil
            return
        }

        guard let touch = touches.first else { return }
        activeTouch = touch
        let loc = touch.location(in: self)
        lastTouchPoint = loc

        if fpsMode {
            // In touchscreen FPS mode, dragging rotates camera relatively without firing unwanted clicks
            return
        }

        if let (nx, ny) = normalizedCoords(for: loc) {
            connection?.sendMouseMove(normX: nx, normY: ny)
            connection?.sendMouseButton(button: 0, isDown: true)
            leftButtonDown = true
        }
    }

    override func touchesMoved(_ touches: Set<UITouch>, with event: UIEvent?) {
        guard inputEnabled, let touch = activeTouch, touches.contains(touch) else { return }
        let loc = touch.location(in: self)

        if fpsMode {
            if let prev = lastTouchPoint {
                let dx = Int16(clamping: Int(((loc.x - prev.x) * 2.0).rounded()))
                let dy = Int16(clamping: Int(((loc.y - prev.y) * 2.0).rounded()))
                if dx != 0 || dy != 0 {
                    connection?.sendMouseRelative(dx: dx, dy: dy)
                }
            }
            lastTouchPoint = loc
            return
        }

        if let (nx, ny) = normalizedCoords(for: loc) {
            connection?.sendMouseMove(normX: nx, normY: ny)
        }
    }

    override func touchesEnded(_ touches: Set<UITouch>, with event: UIEvent?) {
        guard let touch = activeTouch, touches.contains(touch) else { return }
        if leftButtonDown {
            connection?.sendMouseButton(button: 0, isDown: false)
            leftButtonDown = false
        }
        activeTouch = nil
        lastTouchPoint = nil
    }

    override func touchesCancelled(_ touches: Set<UITouch>, with event: UIEvent?) {
        if leftButtonDown {
            connection?.sendMouseButton(button: 0, isDown: false)
            leftButtonDown = false
        }
        activeTouch = nil
        lastTouchPoint = nil
    }

    // MARK: - GCKeyCode -> Windows Virtual-Key Mapping

    nonisolated private static func windowsVK(for code: GCKeyCode) -> UInt16? {
        switch code {
        case .keyA: return 0x41
        case .keyB: return 0x42
        case .keyC: return 0x43
        case .keyD: return 0x44
        case .keyE: return 0x45
        case .keyF: return 0x46
        case .keyG: return 0x47
        case .keyH: return 0x48
        case .keyI: return 0x49
        case .keyJ: return 0x4A
        case .keyK: return 0x4B
        case .keyL: return 0x4C
        case .keyM: return 0x4D
        case .keyN: return 0x4E
        case .keyO: return 0x4F
        case .keyP: return 0x50
        case .keyQ: return 0x51
        case .keyR: return 0x52
        case .keyS: return 0x53
        case .keyT: return 0x54
        case .keyU: return 0x55
        case .keyV: return 0x56
        case .keyW: return 0x57
        case .keyX: return 0x58
        case .keyY: return 0x59
        case .keyZ: return 0x5A

        case .one: return 0x31
        case .two: return 0x32
        case .three: return 0x33
        case .four: return 0x34
        case .five: return 0x35
        case .six: return 0x36
        case .seven: return 0x37
        case .eight: return 0x38
        case .nine: return 0x39
        case .zero: return 0x30

        case .returnOrEnter: return 0x0D
        case .escape: return 0x1B
        case .deleteOrBackspace: return 0x08
        case .tab: return 0x09
        case .spacebar: return 0x20
        case .hyphen: return 0xBD
        case .equalSign: return 0xBB
        case .openBracket: return 0xDB
        case .closeBracket: return 0xDD
        case .backslash: return 0xDC
        case .semicolon: return 0xBA
        case .quote: return 0xDE
        case .graveAccentAndTilde: return 0xC0
        case .comma: return 0xBC
        case .period: return 0xBE
        case .slash: return 0xBF
        case .capsLock: return 0x14

        case .F1: return 0x70
        case .F2: return 0x71
        case .F3: return 0x72
        case .F4: return 0x73
        case .F5: return 0x74
        case .F6: return 0x75
        case .F7: return 0x76
        case .F8: return 0x77
        case .F9: return 0x78
        case .F10: return 0x79
        case .F11: return 0x7A
        case .F12: return 0x7B

        case .insert: return 0x2D
        case .home: return 0x24
        case .pageUp: return 0x21
        case .deleteForward: return 0x2E
        case .end: return 0x23
        case .pageDown: return 0x22
        case .rightArrow: return 0x27
        case .leftArrow: return 0x25
        case .downArrow: return 0x28
        case .upArrow: return 0x26

        case .leftControl: return 0xA2
        case .leftShift: return 0xA0
        case .leftAlt: return 0xA4
        case .leftGUI: return 0x5B
        case .rightControl: return 0xA3
        case .rightShift: return 0xA1
        case .rightAlt: return 0xA5
        case .rightGUI: return 0x5C

        default: return nil
        }
    }
}

/// Hosts RemoteInputUIView so we can toggle iPadOS hardware mouse Pointer Lock (`prefersPointerLocked`) in FPS mode.
final class RemoteInputViewController: UIViewController {
    let inputViewControl = RemoteInputUIView()
    var pointerLocked = false {
        didSet {
            if pointerLocked != oldValue {
                setNeedsUpdateOfPrefersPointerLocked()
            }
        }
    }

    override var prefersPointerLocked: Bool {
        pointerLocked
    }

    override func loadView() {
        view = inputViewControl
    }
}

struct RemoteInputOverlay: UIViewControllerRepresentable {
    let connection: MirrorConnection
    let videoWidth: Int
    let videoHeight: Int
    let fillScreen: Bool
    let inputEnabled: Bool
    let fpsMode: Bool
    @Binding var showSoftwareKeyboard: Bool

    func makeUIViewController(context: Context) -> RemoteInputViewController {
        let vc = RemoteInputViewController()
        vc.inputViewControl.connection = connection
        vc.inputViewControl.videoWidth = videoWidth
        vc.inputViewControl.videoHeight = videoHeight
        vc.inputViewControl.fillScreen = fillScreen
        vc.inputViewControl.inputEnabled = inputEnabled
        vc.inputViewControl.fpsMode = fpsMode
        vc.pointerLocked = fpsMode && inputEnabled
        return vc
    }

    func updateUIViewController(_ vc: RemoteInputViewController, context: Context) {
        let uiView = vc.inputViewControl
        uiView.connection = connection
        uiView.videoWidth = videoWidth
        uiView.videoHeight = videoHeight
        uiView.fillScreen = fillScreen
        uiView.inputEnabled = inputEnabled
        uiView.fpsMode = fpsMode
        vc.pointerLocked = fpsMode && inputEnabled

        if showSoftwareKeyboard && !uiView.isFirstResponder {
            DispatchQueue.main.async {
                uiView.becomeFirstResponder()
            }
        } else if !showSoftwareKeyboard && uiView.isFirstResponder {
            DispatchQueue.main.async {
                uiView.resignFirstResponder()
            }
        }
    }
}
