import AppKit
import CoreGraphics
import Foundation
import SpinelRemoteCore

private final class PipPanelWindow: NSWindow {
    override var canBecomeKey: Bool { true }
    override var canBecomeMain: Bool { true }
}

private final class PipVideoCanvasView: NSView {
    var takeover: Bool = false {
        didSet { window?.invalidateCursorRects(for: self) }
    }
    var mapCommandToCtrl: Bool = true
    var onToggleTakeover: ((Bool) -> Void)?
    var onSendInput: ((SandboxMsgType, Data) -> Void)?
    var onBeforePaste: (() -> Void)?

    private var frameWidth: Int = 0
    private var frameHeight: Int = 0
    private var lastRenderRect: NSRect = .zero
    private var trackingArea: NSTrackingArea?
    private var lastMoveSendTime: TimeInterval = 0

    override var acceptsFirstResponder: Bool { true }
    override var mouseDownCanMoveWindow: Bool { !takeover }

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        wantsLayer = true
        layer?.backgroundColor = NSColor(calibratedWhite: 0.08, alpha: 1.0).cgColor
        layer?.contentsGravity = .resizeAspect
        layer?.cornerRadius = 10
        layer?.masksToBounds = true
    }

    required init?(coder: NSCoder) {
        nil
    }

    override func updateTrackingAreas() {
        super.updateTrackingAreas()
        if let existing = trackingArea {
            removeTrackingArea(existing)
        }
        let area = NSTrackingArea(
            rect: bounds,
            options: [.mouseMoved, .activeAlways, .inVisibleRect],
            owner: self,
            userInfo: nil
        )
        addTrackingArea(area)
        trackingArea = area
    }

    override func resetCursorRects() {
        addCursorRect(bounds, cursor: takeover ? .arrow : .pointingHand)
    }

    func updateFrame(width: Int, height: Int, bgra: Data) {
        guard width > 0, height > 0, bgra.count >= width * height * 4 else { return }
        frameWidth = width
        frameHeight = height

        let cs = CGColorSpaceCreateDeviceRGB()
        let bitmapInfo = CGBitmapInfo.byteOrder32Little.rawValue | CGImageAlphaInfo.noneSkipFirst.rawValue
        guard let provider = CGDataProvider(data: bgra as CFData),
              let cgImg = CGImage(
                width: width,
                height: height,
                bitsPerComponent: 8,
                bitsPerPixel: 32,
                bytesPerRow: width * 4,
                space: cs,
                bitmapInfo: CGBitmapInfo(rawValue: bitmapInfo),
                provider: provider,
                decode: nil,
                shouldInterpolate: true,
                intent: .defaultIntent
              ) else {
            return
        }
        layer?.contents = cgImg
        recomputeAspectRect()
    }

    private func recomputeAspectRect() {
        guard frameWidth > 0, frameHeight > 0, bounds.width > 0, bounds.height > 0 else {
            lastRenderRect = bounds
            return
        }
        let scale = min(bounds.width / CGFloat(frameWidth), bounds.height / CGFloat(frameHeight))
        let rw = CGFloat(frameWidth) * scale
        let rh = CGFloat(frameHeight) * scale
        lastRenderRect = NSRect(
            x: (bounds.width - rw) * 0.5,
            y: (bounds.height - rh) * 0.5,
            width: rw,
            height: rh
        )
    }

    private func normalizedPointer(from event: NSEvent) -> (UInt16, UInt16)? {
        recomputeAspectRect()
        let pt = convert(event.locationInWindow, from: nil)
        guard lastRenderRect.width > 1, lastRenderRect.height > 1 else { return nil }
        let rx = max(0.0, min(1.0, (pt.x - lastRenderRect.minX) / lastRenderRect.width))
        // AppKit origin is bottom-left; Wayland surface origin is top-left.
        let ryTopDown = max(0.0, min(1.0, 1.0 - (pt.y - lastRenderRect.minY) / lastRenderRect.height))
        let nx = UInt16((rx * 10000.0).rounded())
        let ny = UInt16((ryTopDown * 10000.0).rounded())
        return (nx, ny)
    }

    private func sendMouseMove(_ event: NSEvent, force: Bool = false) {
        guard takeover, let (nx, ny) = normalizedPointer(from: event) else { return }
        let now = ProcessInfo.processInfo.systemUptime
        if !force && (now - lastMoveSendTime) < 0.016 { return }
        lastMoveSendTime = now
        var p = Data(capacity: 4)
        p.append(UInt8((nx >> 8) & 0xFF))
        p.append(UInt8(nx & 0xFF))
        p.append(UInt8((ny >> 8) & 0xFF))
        p.append(UInt8(ny & 0xFF))
        onSendInput?(.mouseMove, p)
    }

    private func sendMouseButton(_ evdevBtn: UInt32, pressed: Bool, event: NSEvent) {
        sendMouseMove(event, force: true)
        var p = Data(capacity: 5)
        var bBE = evdevBtn.bigEndian
        withUnsafeBytes(of: &bBE) { p.append(contentsOf: $0) }
        p.append(pressed ? 1 : 0)
        onSendInput?(.mouseBtn, p)
    }

    override func mouseMoved(with event: NSEvent) {
        sendMouseMove(event)
    }

    override func mouseDragged(with event: NSEvent) {
        if takeover {
            sendMouseMove(event)
        } else {
            super.mouseDragged(with: event)
        }
    }

    override func rightMouseDragged(with event: NSEvent) {
        if takeover { sendMouseMove(event) }
    }

    override func otherMouseDragged(with event: NSEvent) {
        if takeover { sendMouseMove(event) }
    }

    override func mouseDown(with event: NSEvent) {
        if !takeover {
            onToggleTakeover?(true)
            return
        }
        window?.makeFirstResponder(self)
        sendMouseButton(272, pressed: true, event: event) // BTN_LEFT
    }

    override func mouseUp(with event: NSEvent) {
        if takeover {
            sendMouseButton(272, pressed: false, event: event)
        }
    }

    override func rightMouseDown(with event: NSEvent) {
        if takeover {
            window?.makeFirstResponder(self)
            sendMouseButton(273, pressed: true, event: event) // BTN_RIGHT
        }
    }

    override func rightMouseUp(with event: NSEvent) {
        if takeover {
            sendMouseButton(273, pressed: false, event: event)
        }
    }

    override func otherMouseDown(with event: NSEvent) {
        if takeover {
            window?.makeFirstResponder(self)
            sendMouseButton(274, pressed: true, event: event) // BTN_MIDDLE
        }
    }

    override func otherMouseUp(with event: NSEvent) {
        if takeover {
            sendMouseButton(274, pressed: false, event: event)
        }
    }

    override func scrollWheel(with event: NSEvent) {
        guard takeover else { return }
        // Invert scrollingDelta to match Linux natural wheel direction
        let dx = -event.scrollingDeltaX
        let dy = -event.scrollingDeltaY
        let scale: Double = event.hasPreciseScrollingDeltas ? 1.5 : 15.0
        let fdx = Int32((dx * scale * 256.0).rounded())
        let fdy = Int32((dy * scale * 256.0).rounded())
        guard fdx != 0 || fdy != 0 else { return }

        var p = Data(capacity: 8)
        var dxBE = UInt32(bitPattern: fdx).bigEndian
        var dyBE = UInt32(bitPattern: fdy).bigEndian
        withUnsafeBytes(of: &dxBE) { p.append(contentsOf: $0) }
        withUnsafeBytes(of: &dyBE) { p.append(contentsOf: $0) }
        onSendInput?(.mouseAxis, p)
    }

    private func sendKey(evdev: UInt32, pressed: Bool, mods: UInt32) {
        var p = Data(capacity: 9)
        var kBE = evdev.bigEndian
        withUnsafeBytes(of: &kBE) { p.append(contentsOf: $0) }
        p.append(pressed ? 1 : 0)
        var mBE = mods.bigEndian
        withUnsafeBytes(of: &mBE) { p.append(contentsOf: $0) }
        onSendInput?(.keyEvent, p)
    }

    private func isPasteShortcut(_ event: NSEvent) -> Bool {
        // kVK_ANSI_V == 9
        guard event.keyCode == 9 else { return false }
        let flags = event.modifierFlags
        return (mapCommandToCtrl && flags.contains(.command)) || flags.contains(.control)
    }

    override func performKeyEquivalent(with event: NSEvent) -> Bool {
        guard takeover, event.type == .keyDown, window?.isKeyWindow == true else {
            return super.performKeyEquivalent(with: event)
        }
        guard event.modifierFlags.contains(.command),
              let evdev = MacToLinuxKeymap.evdevCode(for: event.keyCode, mapCommandToCtrl: mapCommandToCtrl) else {
            return super.performKeyEquivalent(with: event)
        }
        if isPasteShortcut(event) {
            onBeforePaste?()
        }
        let mods = MacToLinuxKeymap.xkbModifiers(from: event.modifierFlags, mapCommandToCtrl: mapCommandToCtrl)
        // AppKit suppresses keyUp for non-modifier keys while Command is held; send press+release pair
        // so the remote Wayland virtual keyboard never gets stuck auto-repeating.
        sendKey(evdev: evdev, pressed: true, mods: mods)
        sendKey(evdev: evdev, pressed: false, mods: mods)
        return true
    }

    override func keyDown(with event: NSEvent) {
        guard takeover else { return }
        if event.keyCode == 53 && event.modifierFlags.contains([.control, .shift]) { // Ctrl+Shift+Esc exits takeover cleanly
            onToggleTakeover?(false)
            return
        }
        guard let evdev = MacToLinuxKeymap.evdevCode(for: event.keyCode, mapCommandToCtrl: mapCommandToCtrl) else {
            return
        }
        if isPasteShortcut(event) {
            onBeforePaste?()
        }
        let mods = MacToLinuxKeymap.xkbModifiers(from: event.modifierFlags, mapCommandToCtrl: mapCommandToCtrl)
        sendKey(evdev: evdev, pressed: true, mods: mods)
    }

    override func keyUp(with event: NSEvent) {
        guard takeover,
              let evdev = MacToLinuxKeymap.evdevCode(for: event.keyCode, mapCommandToCtrl: mapCommandToCtrl) else {
            return
        }
        let mods = MacToLinuxKeymap.xkbModifiers(from: event.modifierFlags, mapCommandToCtrl: mapCommandToCtrl)
        sendKey(evdev: evdev, pressed: false, mods: mods)
    }

    override func flagsChanged(with event: NSEvent) {
        guard takeover else { return }
        let newFlags = event.modifierFlags
        let mods = MacToLinuxKeymap.xkbModifiers(from: newFlags, mapCommandToCtrl: mapCommandToCtrl)
        if let evdev = MacToLinuxKeymap.evdevCode(for: event.keyCode, mapCommandToCtrl: mapCommandToCtrl),
           let pressed = MacToLinuxKeymap.isModifierPressed(macKeyCode: event.keyCode, flags: newFlags) {
            sendKey(evdev: evdev, pressed: pressed, mods: mods)
        }
    }
}

private final class StopToken: @unchecked Sendable {
    private let lock = NSLock()
    private var stopped = false
    var isStopped: Bool {
        lock.lock()
        defer { lock.unlock() }
        return stopped
    }
    func stop() {
        lock.lock()
        stopped = true
        lock.unlock()
    }
}

@MainActor
final class PipWindowController: NSWindowController, NSWindowDelegate {
    private let tunnel: E2eeTunnel
    private let peerName: String
    private let hostMode: Bool
    private let onClosed: () -> Void
    private let rxQueue = DispatchQueue(label: "spinel.mac.pip.rx")
    private let txQueue = DispatchQueue(label: "spinel.mac.pip.tx", qos: .userInitiated)
    private let stopToken = StopToken()
    private var didShutdownTunnel = false

    private let videoView = PipVideoCanvasView(frame: .zero)
    private let modeButton = NSButton(title: "接管键鼠", target: nil, action: nil)
    private let fullButton = NSButton(title: "全屏", target: nil, action: nil)
    private let displayButton = NSButton(title: "显示器 ▾", target: nil, action: nil)
    private let qualityButton = NSButton(title: "画质 ▾", target: nil, action: nil)
    private let appButton = NSButton(title: "+ 应用", target: nil, action: nil)
    private let clipButton = NSButton(title: "剪贴板", target: nil, action: nil)
    private let minButton = NSButton(title: "收起", target: nil, action: nil)
    private let closeButton = NSButton(title: "断开", target: nil, action: nil)
    private let statusLabel = NSTextField(labelWithString: "")

    private var minimized = false
    private var takeover = false
    private var fullScreen = false
    private var preFullScreenFrame: NSRect?
    private var hasReceivedFrame = false
    private var lastFrameWidth = 0
    private var lastFrameHeight = 0
    private var selectedMaxWidth = 0
    private var remoteDisplays: [RemoteDisplayInfo] = []
    private var baseStatusText = ""
    private var sessionErrorText: String?

    private var retryTimer: Timer?
    private var clipTimer: Timer?
    private var lastPasteboardChangeCount: Int = -1
    private var lastSyncedClip: String = ""
    private var lastClipPushAt: Date = .distantPast

    init(peerName: String, hostMode: Bool, tunnel: E2eeTunnel, mapCommandToCtrl: Bool, onClosed: @escaping () -> Void) {
        self.tunnel = tunnel
        self.peerName = peerName
        self.hostMode = hostMode
        self.onClosed = onClosed

        let screenFrame = NSScreen.main?.visibleFrame ?? NSRect(x: 0, y: 0, width: 1440, height: 900)
        let initRect: NSRect
        if hostMode {
            let w = min(1440, max(960, (screenFrame.width * 0.84).rounded()))
            let h = min(900, max(600, (screenFrame.height * 0.84).rounded()))
            initRect = NSRect(
                x: screenFrame.midX - w * 0.5,
                y: screenFrame.midY - h * 0.5,
                width: w,
                height: h
            )
        } else {
            initRect = NSRect(
                x: screenFrame.maxX - 480,
                y: screenFrame.minY + 48,
                width: 440,
                height: 296
            )
        }
        let win = PipPanelWindow(
            contentRect: initRect,
            styleMask: [.borderless, .resizable],
            backing: .buffered,
            defer: false
        )
        win.isOpaque = false
        win.backgroundColor = .clear
        win.level = hostMode ? .normal : .floating
        win.collectionBehavior = [.canJoinAllSpaces, .fullScreenAuxiliary]
        win.isMovableByWindowBackground = true
        win.hasShadow = true
        win.minSize = NSSize(width: 360, height: 210)
        win.title = hostMode ? "Spinel 远程主机 - \(peerName)" : "Spinel 远程沙箱 - \(peerName)"

        super.init(window: win)
        win.delegate = self

        // Enqueue initial session target config (with JPEG rect support), mode, and keyframe request strictly in FIFO order off the main thread.
        sendControl(.sessionConfig, Data([hostMode ? 1 : 0, SandboxSessionCaps.jpegRect]))
        sendControl(.setMode, SandboxModePayload.encode(takeover: hostMode, maxWidth: 0))

        setupUI(peerName: peerName, mapCommandToCtrl: mapCommandToCtrl)
        if hostMode {
            takeover = true
            videoView.takeover = true
            updateToolbarVisibility()
            NSApplication.shared.activate(ignoringOtherApps: true)
            win.makeKeyAndOrderFront(nil)
            win.makeFirstResponder(videoView)
            syncMacClipboardIfNeeded(force: false)
        }

        startRxLoop()
        sendControl(.keyframeReq, Data())
        retryTimer = Timer.scheduledTimer(withTimeInterval: 1.0, repeats: true) { [weak self] _ in
            Task { @MainActor [weak self] in
                guard let self, !self.hasReceivedFrame, !self.stopToken.isStopped else { return }
                self.sendControl(.keyframeReq, Data())
            }
        }
        clipTimer = Timer.scheduledTimer(withTimeInterval: 0.9, repeats: true) { [weak self] _ in
            Task { @MainActor [weak self] in
                self?.pollMacClipboardForAutoSync()
            }
        }
    }

    required init?(coder: NSCoder) {
        nil
    }

    func setMapCommandToCtrl(_ enabled: Bool) {
        videoView.mapCommandToCtrl = enabled
    }

    private func updateToolbarVisibility() {
        modeButton.title = takeover ? "画中画" : "接管键鼠"
        modeButton.toolTip = takeover ? "缩小为悬浮画中画（快捷键 Ctrl+Shift+Esc）" : "放大并接管键鼠操作"
        fullButton.isHidden = !takeover
        fullButton.title = fullScreen ? "退出全屏" : "全屏"
        qualityButton.isHidden = !takeover
        displayButton.isHidden = remoteDisplays.count <= 1
    }

    private func flashStatus(_ text: String) {
        statusLabel.stringValue = text
        DispatchQueue.main.asyncAfter(deadline: .now() + 1.8) { [weak self] in
            guard let self, self.statusLabel.stringValue == text else { return }
            self.statusLabel.stringValue = self.baseStatusText
        }
    }

    private func setupUI(peerName: String, mapCommandToCtrl: Bool) {
        guard let win = window else { return }

        let glass = NSVisualEffectView(frame: win.contentView?.bounds ?? .zero)
        glass.autoresizingMask = [.width, .height]
        glass.material = .hudWindow
        glass.state = .active
        glass.wantsLayer = true
        glass.layer?.cornerRadius = 14
        glass.layer?.masksToBounds = true
        glass.layer?.borderWidth = 1
        glass.layer?.borderColor = NSColor.white.withAlphaComponent(0.18).cgColor
        win.contentView = glass

        let dot = NSView()
        dot.wantsLayer = true
        dot.layer?.backgroundColor = (hostMode ? NSColor.systemBlue : NSColor.systemGreen).cgColor
        dot.layer?.cornerRadius = 4
        dot.translatesAutoresizingMaskIntoConstraints = false
        NSLayoutConstraint.activate([
            dot.widthAnchor.constraint(equalToConstant: 8),
            dot.heightAnchor.constraint(equalToConstant: 8)
        ])

        baseStatusText = "\(peerName) · \(hostMode ? "主机" : "沙箱") · \(tunnel.transportLabel)"
        statusLabel.stringValue = baseStatusText
        statusLabel.font = .systemFont(ofSize: 12, weight: .semibold)
        statusLabel.textColor = .labelColor
        statusLabel.lineBreakMode = .byTruncatingTail
        statusLabel.setContentCompressionResistancePriority(.defaultLow, for: .horizontal)

        for btn in [modeButton, fullButton, displayButton, qualityButton, appButton, clipButton, minButton, closeButton] {
            btn.bezelStyle = .rounded
            btn.controlSize = .small
        }
        modeButton.target = self
        modeButton.action = #selector(onToggleModeClicked)
        fullButton.target = self
        fullButton.action = #selector(onToggleFullScreenClicked)
        displayButton.target = self
        displayButton.action = #selector(onSelectDisplayClicked)
        qualityButton.target = self
        qualityButton.action = #selector(onSelectQualityClicked)
        appButton.target = self
        appButton.action = #selector(onLaunchAppClicked)
        clipButton.target = self
        clipButton.action = #selector(onSyncClipboardClicked)
        clipButton.toolTip = "立即同步 Mac 剪贴板到远端（接管中已自动双向同步）"
        minButton.target = self
        minButton.action = #selector(onToggleMinimizeClicked)
        closeButton.target = self
        closeButton.action = #selector(onDisconnectClicked)
        closeButton.contentTintColor = .systemRed

        updateToolbarVisibility()

        let header = NSStackView(views: [dot, statusLabel, modeButton, fullButton, displayButton, qualityButton, appButton, clipButton, minButton, closeButton])
        header.orientation = .horizontal
        header.alignment = .centerY
        header.spacing = 5
        header.translatesAutoresizingMaskIntoConstraints = false

        videoView.translatesAutoresizingMaskIntoConstraints = false
        videoView.mapCommandToCtrl = mapCommandToCtrl
        videoView.onToggleTakeover = { [weak self] on in
            self?.setTakeover(on)
        }
        videoView.onSendInput = { [weak self] type, data in
            self?.sendControl(type, data)
        }
        videoView.onBeforePaste = { [weak self] in
            self?.prepareClipboardBeforePaste()
        }

        glass.addSubview(header)
        glass.addSubview(videoView)

        NSLayoutConstraint.activate([
            header.topAnchor.constraint(equalTo: glass.topAnchor, constant: 8),
            header.leadingAnchor.constraint(equalTo: glass.leadingAnchor, constant: 12),
            header.trailingAnchor.constraint(equalTo: glass.trailingAnchor, constant: -12),
            header.heightAnchor.constraint(equalToConstant: 26),

            videoView.topAnchor.constraint(equalTo: header.bottomAnchor, constant: 8),
            videoView.leadingAnchor.constraint(equalTo: glass.leadingAnchor, constant: 8),
            videoView.trailingAnchor.constraint(equalTo: glass.trailingAnchor, constant: -8),
            videoView.bottomAnchor.constraint(equalTo: glass.bottomAnchor, constant: -8)
        ])
    }

    private func sendControl(_ type: SandboxMsgType, _ data: Data) {
        let tun = tunnel
        txQueue.async {
            _ = tun.sendMsg(type: type, payload: data)
        }
    }

    @discardableResult
    private func syncMacClipboardIfNeeded(force: Bool, graceDelayMs: UInt32 = 0) -> Bool {
        guard !stopToken.isStopped, tunnel.isOpen else { return false }
        let pb = NSPasteboard.general
        let cc = pb.changeCount
        if !force && cc == lastPasteboardChangeCount { return false }
        lastPasteboardChangeCount = cc
        guard let str = pb.string(forType: .string), !str.isEmpty, str.utf8.count <= 256 * 1024 else { return false }
        if !force && str == lastSyncedClip { return false }
        lastSyncedClip = str
        lastClipPushAt = Date()
        let payload = Data(str.utf8)
        let tun = tunnel
        txQueue.async {
            _ = tun.sendMsg(type: .clipText, payload: payload)
            if graceDelayMs > 0 {
                usleep(graceDelayMs * 1000)
            }
        }
        return true
    }

    private func prepareClipboardBeforePaste() {
        let pushed = syncMacClipboardIfNeeded(force: false, graceDelayMs: 45)
        if !pushed && Date().timeIntervalSince(lastClipPushAt) < 0.06 {
            // Clipboard was just pushed (e.g. on windowDidBecomeKey); give remote wl-copy a brief moment before Ctrl+V.
            txQueue.async {
                usleep(40_000)
            }
        }
    }

    private func pollMacClipboardForAutoSync() {
        guard takeover else { return }
        syncMacClipboardIfNeeded(force: false)
    }

    func windowDidBecomeKey(_ notification: Notification) {
        if takeover {
            syncMacClipboardIfNeeded(force: false)
        }
    }

    private func setFullScreen(_ enabled: Bool) {
        guard let win = window, fullScreen != enabled else { return }
        fullScreen = enabled
        if enabled {
            if !takeover { setTakeover(true) }
            preFullScreenFrame = win.frame
            win.level = .floating
            let target = win.screen?.visibleFrame ?? NSScreen.main?.visibleFrame ?? win.frame
            win.setFrame(target, display: true, animate: true)
            NSApplication.shared.activate(ignoringOtherApps: true)
            win.makeKeyAndOrderFront(nil)
            win.makeFirstResponder(videoView)
            syncMacClipboardIfNeeded(force: false)
        } else {
            win.level = hostMode ? .normal : .floating
            if let prev = preFullScreenFrame {
                win.setFrame(prev, display: true, animate: true)
                preFullScreenFrame = nil
            }
        }
        updateToolbarVisibility()
    }

    private func setTakeover(_ enabled: Bool) {
        guard takeover != enabled else { return }
        if !enabled && fullScreen {
            fullScreen = false
            preFullScreenFrame = nil
        }
        takeover = enabled
        videoView.takeover = enabled
        sendControl(.setMode, SandboxModePayload.encode(takeover: enabled, maxWidth: selectedMaxWidth))
        updateToolbarVisibility()

        guard let win = window else { return }
        if enabled {
            if minimized {
                minimized = false
                videoView.isHidden = false
                minButton.title = "收起"
            }
            win.level = hostMode ? .normal : .floating
            let vis = win.screen?.visibleFrame ?? NSScreen.main?.visibleFrame ?? NSRect(x: 0, y: 0, width: 1440, height: 900)
            let targetW: CGFloat = hostMode ? min(1440, max(960, (vis.width * 0.84).rounded())) : min(1180, max(920, (vis.width * 0.72).rounded()))
            let targetH: CGFloat = hostMode ? min(900, max(600, (vis.height * 0.84).rounded())) : min(740, max(580, (vis.height * 0.72).rounded()))
            var frame = win.frame
            frame.origin.x -= (targetW - frame.width) * 0.5
            frame.origin.y -= (targetH - frame.height) * 0.5
            frame.size = NSSize(width: targetW, height: targetH)
            frame.origin.x = max(vis.minX + 12, min(frame.origin.x, vis.maxX - frame.width - 12))
            frame.origin.y = max(vis.minY + 12, min(frame.origin.y, vis.maxY - frame.height - 12))
            win.setFrame(frame, display: true, animate: true)
            NSApplication.shared.activate(ignoringOtherApps: true)
            win.makeKeyAndOrderFront(nil)
            win.makeFirstResponder(videoView)
            syncMacClipboardIfNeeded(force: false)
        } else {
            win.level = .floating
            var frame = win.frame
            let targetW: CGFloat = 440
            let targetH: CGFloat = 296
            frame.origin.x += (frame.width - targetW)
            frame.origin.y += (frame.height - targetH)
            frame.size = NSSize(width: targetW, height: targetH)
            win.setFrame(frame, display: true, animate: true)
        }
    }

    @objc private func onToggleModeClicked() {
        setTakeover(!takeover)
    }

    @objc private func onToggleFullScreenClicked() {
        setFullScreen(!fullScreen)
    }

    @objc private func onSelectDisplayClicked() {
        guard !remoteDisplays.isEmpty else { return }
        let menu = NSMenu(title: "选择远程显示器")
        for disp in remoteDisplays {
            let res = (disp.w > 0 && disp.h > 0) ? " (\(disp.w)×\(disp.h))" : ""
            let item = NSMenuItem(title: "\(disp.name)\(res)", action: #selector(onChooseDisplay(_:)), keyEquivalent: "")
            item.target = self
            item.tag = disp.index
            item.state = disp.active ? .on : .off
            menu.addItem(item)
        }
        menu.popUp(positioning: nil, at: NSPoint(x: 0, y: displayButton.bounds.height + 4), in: displayButton)
    }

    @objc private func onChooseDisplay(_ sender: NSMenuItem) {
        let idx = UInt8(max(0, min(255, sender.tag)))
        sendControl(.selectDisplay, Data([idx]))
    }

    @objc private func onSelectQualityClicked() {
        let menu = NSMenu(title: "远程画质上限")
        let presets: [(String, Int)] = [
            ("自动（推荐）", 0),
            ("流畅 720p (1280px)", 1280),
            ("高清 1080p (1920px)", 1920),
            ("超清 2K (2560px)", 2560),
            ("原画 4K (3840px)", 3840)
        ]
        for (title, mw) in presets {
            let item = NSMenuItem(title: title, action: #selector(onChooseQuality(_:)), keyEquivalent: "")
            item.target = self
            item.tag = mw
            item.state = (selectedMaxWidth == mw) ? .on : .off
            menu.addItem(item)
        }
        menu.popUp(positioning: nil, at: NSPoint(x: 0, y: qualityButton.bounds.height + 4), in: qualityButton)
    }

    @objc private func onChooseQuality(_ sender: NSMenuItem) {
        selectedMaxWidth = sender.tag
        sendControl(.setMode, SandboxModePayload.encode(takeover: takeover, maxWidth: selectedMaxWidth))
        flashStatus("画质已切换: \(sender.title)")
    }

    @objc private func onLaunchAppClicked() {
        let menu = NSMenu(title: hostMode ? "在远程主机启动" : "在远程沙箱中启动")
        for (label, bin) in [
            ("终端 (Spinel Terminal)", "spinel-terminal"),
            ("文件管理器 (Spinel Files)", "spinel-files"),
            ("浏览器 (Chromium)", "chromium"),
            ("VS Code", "code")
        ] {
            let item = NSMenuItem(title: label, action: #selector(onLaunchPreset(_:)), keyEquivalent: "")
            item.target = self
            item.representedObject = bin
            menu.addItem(item)
        }
        menu.popUp(positioning: nil, at: NSPoint(x: 0, y: appButton.bounds.height + 4), in: appButton)
    }

    @objc private func onLaunchPreset(_ sender: NSMenuItem) {
        guard let bin = sender.representedObject as? String else { return }
        sendControl(.launchApp, Data(bin.utf8))
    }

    @objc private func onSyncClipboardClicked() {
        if let str = NSPasteboard.general.string(forType: .string), !str.isEmpty, str.utf8.count <= 256 * 1024 {
            syncMacClipboardIfNeeded(force: true)
            flashStatus(hostMode ? "已同步剪贴板到远程主机" : "已同步剪贴板到远程沙箱")
        }
    }

    @objc private func onToggleMinimizeClicked() {
        guard let win = window else { return }
        minimized.toggle()
        if minimized {
            if takeover { setTakeover(false) }
            videoView.isHidden = true
            minButton.title = "展开"
            var frame = win.frame
            let delta = frame.height - 44
            frame.origin.y += delta
            frame.size.height = 44
            win.minSize = NSSize(width: 360, height: 44)
            win.setFrame(frame, display: true, animate: true)
        } else {
            videoView.isHidden = false
            minButton.title = "收起"
            var frame = win.frame
            frame.origin.y -= (296 - frame.height)
            frame.size.height = 296
            win.minSize = NSSize(width: 360, height: 210)
            win.setFrame(frame, display: true, animate: true)
            sendControl(.keyframeReq, Data())
        }
    }

    @objc private func onDisconnectClicked() {
        disconnectAndClose()
    }

    private func shutdownTunnelOnce() {
        retryTimer?.invalidate()
        retryTimer = nil
        clipTimer?.invalidate()
        clipTimer = nil
        stopToken.stop()
        guard !didShutdownTunnel else { return }
        didShutdownTunnel = true
        let tun = tunnel
        txQueue.async {
            _ = tun.sendMsg(type: .bye, payload: Data())
            tun.close()
        }
    }

    func disconnectAndClose() {
        shutdownTunnelOnce()
        window?.close()
    }

    func windowWillClose(_ notification: Notification) {
        shutdownTunnelOnce()
        onClosed()
    }

    private final class FrameRenderCoalescer: @unchecked Sendable {
        private let lock = NSLock()
        private var scheduled = false
        private var latest: (Int, Int, Data)?

        func enqueue(width: Int, height: Int, bgra: Data) -> Bool {
            lock.lock()
            defer { lock.unlock() }
            latest = (width, height, bgra)
            if scheduled { return false }
            scheduled = true
            return true
        }

        func drain() -> (Int, Int, Data)? {
            lock.lock()
            defer { lock.unlock() }
            scheduled = false
            let out = latest
            latest = nil
            return out
        }
    }

    private func startRxLoop() {
        let tun = tunnel
        let stop = stopToken
        let tx = txQueue
        let coalescer = FrameRenderCoalescer()
        rxQueue.async { [weak self] in
            let dec = TileDecoder()
            var lastKF = Date.distantPast
            var lastRx = Date()
            var lastKeepaliveTx = Date()
            while !stop.isStopped, tun.isOpen {
                guard let msg = tun.recvMsg(timeoutMs: 250) else {
                    let now = Date()
                    if tun.isUDP {
                        if now.timeIntervalSince(lastRx) > 12.0 {
                            tun.close()
                            break
                        }
                        if now.timeIntervalSince(lastKeepaliveTx) >= 3.0 {
                            lastKeepaliveTx = now
                            tx.async {
                                _ = tun.sendMsg(type: .keepalive, payload: Data())
                            }
                        }
                    }
                    if dec.width == 0 && now.timeIntervalSince(lastKF) > 1.2 {
                        lastKF = now
                        tx.async {
                            _ = tun.sendMsg(type: .keyframeReq, payload: Data())
                        }
                    }
                    continue
                }
                lastRx = Date()
                if msg.type == SandboxMsgType.keepalive.rawValue {
                    continue
                }
                if msg.type == SandboxMsgType.bye.rawValue {
                    tun.close()
                    break
                }
                if msg.type == SandboxMsgType.sessionError.rawValue {
                    let errStr = String(data: msg.payload, encoding: .utf8) ?? "远程主机拒绝连接"
                    Task { @MainActor [weak self] in
                        guard let self else { return }
                        self.sessionErrorText = errStr
                        self.baseStatusText = errStr
                        self.statusLabel.stringValue = errStr
                    }
                    break
                }
                if msg.type == SandboxMsgType.clipText.rawValue,
                   let text = String(data: msg.payload, encoding: .utf8),
                   !text.isEmpty {
                    Task { @MainActor [weak self] in
                        guard let self, text != self.lastSyncedClip else { return }
                        self.lastSyncedClip = text
                        let pb = NSPasteboard.general
                        pb.clearContents()
                        pb.setString(text, forType: .string)
                        self.lastPasteboardChangeCount = pb.changeCount
                        self.flashStatus("已接收远程剪贴板")
                    }
                    continue
                }
                if msg.type == SandboxMsgType.displayList.rawValue,
                   let list = try? JSONDecoder().decode([RemoteDisplayInfo].self, from: msg.payload) {
                    Task { @MainActor [weak self] in
                        guard let self else { return }
                        self.remoteDisplays = list
                        self.updateToolbarVisibility()
                    }
                    continue
                }
                if msg.type == SandboxMsgType.frameTile.rawValue {
                    if dec.decodeTileFrame(msg.payload) {
                        if coalescer.enqueue(width: dec.width, height: dec.height, bgra: dec.bgra) {
                            Task { @MainActor [weak self] in
                                guard let self, let (w, h, bgraCopy) = coalescer.drain() else { return }
                                if !self.hasReceivedFrame || self.lastFrameWidth != w || self.lastFrameHeight != h {
                                    self.hasReceivedFrame = true
                                    self.lastFrameWidth = w
                                    self.lastFrameHeight = h
                                    self.retryTimer?.invalidate()
                                    self.retryTimer = nil
                                    self.baseStatusText = "\(self.peerName) · \(self.hostMode ? "主机" : "沙箱") · \(tun.transportLabel) · \(w)×\(h)"
                                    self.statusLabel.stringValue = self.baseStatusText
                                }
                                self.videoView.updateFrame(width: w, height: h, bgra: bgraCopy)
                            }
                        }
                    } else if Date().timeIntervalSince(lastKF) > 0.8 {
                        lastKF = Date()
                        tx.async {
                            _ = tun.sendMsg(type: .keyframeReq, payload: Data())
                        }
                    }
                }
            }
            Task { @MainActor [weak self] in
                guard let self else { return }
                if let err = self.sessionErrorText, !err.isEmpty {
                    self.statusLabel.stringValue = err
                } else {
                    self.statusLabel.stringValue = "连接已断开"
                }
            }
        }
    }
}
