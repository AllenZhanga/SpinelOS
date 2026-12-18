import AppKit
import CoreGraphics
import CryptoKit
import Foundation
import ImageIO
import SpinelRemoteCore
import UniformTypeIdentifiers
import zlib

func check(_ cond: @autoclosure () -> Bool, _ msg: String) {
    if !cond() {
        fputs("FAIL: \(msg)\n", stderr)
        exit(1)
    }
}

@main
enum SpinelRemoteSelfTest {
    static func main() {
        // 1. Ed25519 sign/verify
        let priv = Curve25519.Signing.PrivateKey()
        let pubHex = SpinelCrypto.hexEncode(priv.publicKey.rawRepresentation)
        guard let sig = SpinelCrypto.signEd25519(privKey: priv, message: "sess01|ephpub") else {
            fputs("FAIL: signEd25519\n", stderr)
            exit(1)
        }
        check(SpinelCrypto.verifyEd25519(pubHex: pubHex, message: "sess01|ephpub", sigHex: sig), "ed25519 valid")
        check(!SpinelCrypto.verifyEd25519(pubHex: pubHex, message: "sess01|tampered", sigHex: sig), "ed25519 reject tamper")

        // 2. X25519 + SHA256 KDF + ChaCha20-Poly1305 AEAD
        let alice = Curve25519.KeyAgreement.PrivateKey()
        let bob = Curve25519.KeyAgreement.PrivateKey()
        let aliceHex = SpinelCrypto.hexEncode(alice.publicKey.rawRepresentation)
        let bobHex = SpinelCrypto.hexEncode(bob.publicKey.rawRepresentation)
        guard let k1 = SpinelCrypto.deriveSessionKey(myPriv: alice, peerPubHex: bobHex, sessionID: "sid123"),
              let k2 = SpinelCrypto.deriveSessionKey(myPriv: bob, peerPubHex: aliceHex, sessionID: "sid123") else {
            fputs("FAIL: deriveSessionKey\n", stderr)
            exit(1)
        }
        check(k1.withUnsafeBytes { Data($0) } == k2.withUnsafeBytes { Data($0) }, "shared session keys match")

        let plain = Data([1, 2, 3, 4, 5, 6, 7])
        guard let ct = SpinelCrypto.aeadEncrypt(key: k1, seq: 9, dirBit: 1, plaintext: plain),
              let pt = SpinelCrypto.aeadDecrypt(key: k2, seq: 9, dirBit: 1, combined: ct) else {
            fputs("FAIL: AEAD encrypt/decrypt\n", stderr)
            exit(1)
        }
        check(pt == plain, "AEAD roundtrip")
        var bad = Data(ct)
        bad[bad.startIndex] ^= 0xFF
        check(SpinelCrypto.aeadDecrypt(key: k2, seq: 9, dirBit: 1, combined: bad) == nil, "AEAD tamper reject")

        // 3. Tile frame decode roundtrip
        let w: UInt16 = 64
        let h: UInt16 = 64
        var rawTile = Data([0, 0, 0, 0])
        var pixels = Data(repeating: 0, count: 64 * 64 * 4)
        for i in stride(from: 0, to: pixels.count, by: 4) {
            pixels[i] = 0x11
            pixels[i + 1] = 0x22
            pixels[i + 2] = 0x33
            pixels[i + 3] = 0xFF
        }
        rawTile.append(pixels)
        let bound = Int(compressBound(uLong(rawTile.count)))
        var comp = [UInt8](repeating: 0, count: bound)
        var compLen = uLongf(bound)
        let zrc = rawTile.withUnsafeBytes { src in
            compress2(&comp, &compLen, src.bindMemory(to: UInt8.self).baseAddress, uLong(rawTile.count), 1)
        }
        check(zrc == Z_OK, "zlib compress2")
        var pkt = Data([UInt8(w >> 8), UInt8(w & 0xFF), UInt8(h >> 8), UInt8(h & 0xFF), 1, 0, 64, 0, 1])
        let rawLen = UInt32(rawTile.count).bigEndian
        withUnsafeBytes(of: rawLen) { pkt.append(contentsOf: $0) }
        pkt.append(contentsOf: comp.prefix(Int(compLen)))

        let dec = TileDecoder()
        check(dec.decodeTileFrame(pkt), "decodeTileFrame")
        check(dec.width == 64 && dec.height == 64 && dec.bgra == pixels, "decoded BGRA match")

        // 4. Host/port & macOS->Linux keycode map
        let v4 = splitHostPort("123.45.67.89:7443")
        check(v4?.host == "123.45.67.89" && v4?.port == 7443, "splitHostPort v4")
        let v6 = splitHostPort("[2001:db8::1]:7444")
        check(v6?.host == "2001:db8::1" && v6?.port == 7444, "splitHostPort v6")
        check(MacToLinuxKeymap.evdevCode(for: 0, mapCommandToCtrl: true) == 30, "key A")
        check(MacToLinuxKeymap.evdevCode(for: 55, mapCommandToCtrl: true) == 29, "Cmd->Ctrl")
        check(MacToLinuxKeymap.evdevCode(for: 55, mapCommandToCtrl: false) == 125, "Cmd->Meta")

        // 5. Host remote control protocol messages, peer decoding & display list
        check(SandboxMsgType.sessionConfig.rawValue == 13, "sessionConfig id")
        check(SandboxMsgType.sessionError.rawValue == 14, "sessionError id")
        check(SandboxMsgType.displayList.rawValue == 15, "displayList id")
        check(SandboxMsgType.selectDisplay.rawValue == 16, "selectDisplay id")
        check(SandboxMsgType.keepalive.rawValue == 17, "keepalive id")

        // 5b. Exact modifier key press/release detection (including simultaneous Left+Right modifiers)
        let leftShiftOnly = NSEvent.ModifierFlags(rawValue: NSEvent.ModifierFlags.shift.rawValue | 0x0000_0002)
        let bothShifts = NSEvent.ModifierFlags(rawValue: NSEvent.ModifierFlags.shift.rawValue | 0x0000_0002 | 0x0000_0004)
        check(MacToLinuxKeymap.isModifierPressed(macKeyCode: 56, flags: leftShiftOnly) == true, "left shift pressed")
        check(MacToLinuxKeymap.isModifierPressed(macKeyCode: 60, flags: leftShiftOnly) == false, "right shift released while left shift held")
        check(MacToLinuxKeymap.isModifierPressed(macKeyCode: 60, flags: bothShifts) == true, "right shift pressed while left shift held")
        check(MacToLinuxKeymap.isModifierPressed(macKeyCode: 56, flags: []) == false, "left shift released")
        check(MacToLinuxKeymap.isModifierPressed(macKeyCode: 57, flags: [.capsLock]) == true, "capslock on")
        check(MacToLinuxKeymap.isModifierPressed(macKeyCode: 57, flags: []) == false, "capslock off")
        check(MacToLinuxKeymap.isModifierPressed(macKeyCode: 55, flags: [.command, .shift]) == true, "cmd pressed with shift")
        check(MacToLinuxKeymap.isModifierPressed(macKeyCode: 55, flags: [.shift]) == false, "cmd released while shift held")
        check(MacToLinuxKeymap.isModifierPressed(macKeyCode: 0, flags: [.shift]) == nil, "non-modifier returns nil")

        let modePayload = SandboxModePayload.encode(takeover: true, maxWidth: 2560)
        check(modePayload == Data([1, 0x0A, 0x00]), "mode payload 2560")

        let peerJSON = #"{"device_id":"d1","name":"Desk","online":true,"allow_remote":false,"allow_host_remote":true}"#
        let decodedPeer = try? JSONDecoder().decode(RelayPeerDevice.self, from: Data(peerJSON.utf8))
        check(decodedPeer?.allowHostRemote == true && decodedPeer?.allowRemote == false, "decode allow_host_remote")

        let dispJSON = #"[{"index":0,"name":"DP-1","w":2560,"h":1440,"active":true},{"index":1,"name":"HDMI-A-1","w":1920,"h":1080,"active":false}]"#
        let decodedDisps = try? JSONDecoder().decode([RemoteDisplayInfo].self, from: Data(dispJSON.utf8))
        check(decodedDisps?.count == 2 && decodedDisps?[0].name == "DP-1" && decodedDisps?[1].w == 1920, "decode displays")

        // 6. Hybrid JPEG dirty-rect decode (orientation + BGRA channel order + offset blit)
        check(SandboxSessionCaps.jpegRect == 0x01, "sessionCapJpegRect")
        let rw = 32
        let rh = 32
        var srcBgra = [UInt8](repeating: 0, count: rw * rh * 4)
        for y in 0..<rh {
            for x in 0..<rw {
                let off = (y * rw + x) * 4
                if y < rh / 2 {
                    // Top half: pure Red in LE BGRA (B=0, G=0, R=255, A=255)
                    srcBgra[off + 0] = 0
                    srcBgra[off + 1] = 0
                    srcBgra[off + 2] = 255
                    srcBgra[off + 3] = 255
                } else {
                    // Bottom half: pure Blue in LE BGRA (B=255, G=0, R=0, A=255)
                    srcBgra[off + 0] = 255
                    srcBgra[off + 1] = 0
                    srcBgra[off + 2] = 0
                    srcBgra[off + 3] = 255
                }
            }
        }
        let cs = CGColorSpaceCreateDeviceRGB()
        let binfo = CGBitmapInfo.byteOrder32Little.rawValue | CGImageAlphaInfo.noneSkipFirst.rawValue
        let prov = CGDataProvider(data: Data(srcBgra) as CFData)!
        let testImg = CGImage(
            width: rw, height: rh, bitsPerComponent: 8, bitsPerPixel: 32, bytesPerRow: rw * 4,
            space: cs, bitmapInfo: CGBitmapInfo(rawValue: binfo),
            provider: prov, decode: nil, shouldInterpolate: false, intent: .defaultIntent
        )!
        let jpegOut = NSMutableData()
        let dest = CGImageDestinationCreateWithData(jpegOut, UTType.jpeg.identifier as CFString, 1, nil)!
        CGImageDestinationAddImage(dest, testImg, [kCGImageDestinationLossyCompressionQuality: 0.92] as CFDictionary)
        check(CGImageDestinationFinalize(dest), "encode test JPEG")

        var jp = Data()
        let fw: UInt16 = 64
        let fh: UInt16 = 64
        let rx: UInt16 = 16
        let ry: UInt16 = 16
        let urw = UInt16(rw)
        let urh = UInt16(rh)
        for v in [fw, fh] { jp.append(UInt8(v >> 8)); jp.append(UInt8(v & 0xFF)) }
        jp.append(0x03) // FLAG_KEYFRAME | FLAG_JPEG_RECT
        for v in [rx, ry, urw, urh] { jp.append(UInt8(v >> 8)); jp.append(UInt8(v & 0xFF)) }
        jp.append(jpegOut as Data)

        let jdec = TileDecoder()
        check(jdec.decodeTileFrame(jp), "decode jpeg rect")
        check(jdec.width == 64 && jdec.height == 64, "jpeg canvas dims")
        let topPxOff = ((16 + 4) * 64 + (16 + 4)) * 4
        let botPxOff = ((16 + 26) * 64 + (16 + 4)) * 4
        check(jdec.bgra[topPxOff + 2] > 200 && jdec.bgra[topPxOff + 0] < 50, "jpeg top row is red")
        check(jdec.bgra[botPxOff + 0] > 200 && jdec.bgra[botPxOff + 2] < 50, "jpeg bottom row is blue")

        print("All SpinelRemoteCore self-tests passed.")
    }
}
