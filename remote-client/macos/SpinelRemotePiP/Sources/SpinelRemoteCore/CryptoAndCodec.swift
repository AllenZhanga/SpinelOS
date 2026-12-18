import CoreGraphics
import CryptoKit
import Foundation
import ImageIO
import zlib

public enum SandboxMsgType: UInt8, Sendable {
    case frameTile = 1
    case mouseMove = 2
    case mouseBtn = 3
    case mouseAxis = 4
    case keyEvent = 5
    case setMode = 6
    case clipText = 7
    case launchApp = 8
    case keyframeReq = 9
    case bye = 10
    case aiState = 11
    case aiAction = 12
    case sessionConfig = 13
    case sessionError = 14
    case displayList = 15
    case selectDisplay = 16
    case keepalive = 17
}

public struct RemoteDisplayInfo: Codable, Identifiable, Equatable, Sendable {
    public var id: Int { index }
    public let index: Int
    public let name: String
    public let w: Int
    public let h: Int
    public let active: Bool

    public init(index: Int, name: String, w: Int, h: Int, active: Bool) {
        self.index = index
        self.name = name
        self.w = w
        self.h = h
        self.active = active
    }
}

public enum SandboxSessionCaps {
    public static let jpegRect: UInt8 = 0x01
}

public enum SandboxModePayload {
    public static func encode(takeover: Bool, maxWidth: Int = 0) -> Data {
        let clamped = max(0, min(3840, maxWidth))
        let mw = UInt16(clamped)
        return Data([
            takeover ? 1 : 0,
            UInt8((mw >> 8) & 0xFF),
            UInt8(mw & 0xFF)
        ])
    }
}

public enum SpinelCrypto {
    public static func hexEncode(_ data: Data) -> String {
        data.map { String(format: "%02x", $0) }.joined()
    }

    public static func hexDecode(_ hex: String) -> Data? {
        let clean = hex.trimmingCharacters(in: .whitespacesAndNewlines)
        guard clean.count % 2 == 0 else { return nil }
        var out = Data(capacity: clean.count / 2)
        var idx = clean.startIndex
        while idx < clean.endIndex {
            let next = clean.index(idx, offsetBy: 2)
            guard let byte = UInt8(clean[idx..<next], radix: 16) else { return nil }
            out.append(byte)
            idx = next
        }
        return out
    }

    public static func deriveSessionKey(myPriv: Curve25519.KeyAgreement.PrivateKey, peerPubHex: String, sessionID: String) -> SymmetricKey? {
        guard let peerRaw = hexDecode(peerPubHex),
              let peerPub = try? Curve25519.KeyAgreement.PublicKey(rawRepresentation: peerRaw),
              let shared = try? myPriv.sharedSecretFromKeyAgreement(with: peerPub) else {
            return nil
        }
        let sharedData = shared.withUnsafeBytes { Data($0) }
        var hasher = SHA256()
        hasher.update(data: Data("spinel-e2ee-v1|".utf8))
        hasher.update(data: sharedData)
        hasher.update(data: Data(sessionID.utf8))
        let digest = hasher.finalize()
        return SymmetricKey(data: Data(digest))
    }

    public static func makeNonce(seq: UInt64, dirBit: UInt8) -> ChaChaPoly.Nonce? {
        var bytes = [UInt8](repeating: 0, count: 12)
        bytes[0] = dirBit
        var be = seq.bigEndian
        withUnsafeBytes(of: &be) { raw in
            for i in 0..<8 {
                bytes[4 + i] = raw[i]
            }
        }
        return try? ChaChaPoly.Nonce(data: bytes)
    }

    public static func aeadEncrypt(key: SymmetricKey, seq: UInt64, dirBit: UInt8, plaintext: Data) -> Data? {
        guard let nonce = makeNonce(seq: seq, dirBit: dirBit),
              let box = try? ChaChaPoly.seal(plaintext, using: key, nonce: nonce) else {
            return nil
        }
        var combined = Data(capacity: box.ciphertext.count + box.tag.count)
        combined.append(box.ciphertext)
        combined.append(box.tag)
        return combined
    }

    public static func aeadDecrypt(key: SymmetricKey, seq: UInt64, dirBit: UInt8, combined: Data) -> Data? {
        guard combined.count >= 16,
              let nonce = makeNonce(seq: seq, dirBit: dirBit) else {
            return nil
        }
        let split = combined.count - 16
        let ct = Data(combined.prefix(split))
        let tag = Data(combined.suffix(16))
        guard let box = try? ChaChaPoly.SealedBox(nonce: nonce, ciphertext: ct, tag: tag) else {
            return nil
        }
        return try? ChaChaPoly.open(box, using: key)
    }

    public static func signEd25519(privKey: Curve25519.Signing.PrivateKey, message: String) -> String? {
        guard let sig = try? privKey.signature(for: Data(message.utf8)) else { return nil }
        return hexEncode(sig)
    }

    public static func verifyEd25519(pubHex: String, message: String, sigHex: String) -> Bool {
        guard let pubRaw = hexDecode(pubHex),
              let sigRaw = hexDecode(sigHex),
              let pubKey = try? Curve25519.Signing.PublicKey(rawRepresentation: pubRaw) else {
            return false
        }
        return pubKey.isValidSignature(sigRaw, for: Data(message.utf8))
    }
}

public final class TileDecoder {
    public private(set) var width: Int = 0
    public private(set) var height: Int = 0
    public private(set) var bgra = Data()

    public init() {}

    public func reset() {
        width = 0
        height = 0
        bgra.removeAll(keepingCapacity: false)
    }

    public func decodeTileFrame(_ packet: Data) -> Bool {
        guard packet.count >= 13 else { return false }
        let bytes = [UInt8](packet)
        let w = Int((UInt16(bytes[0]) << 8) | UInt16(bytes[1]))
        let h = Int((UInt16(bytes[2]) << 8) | UInt16(bytes[3]))
        let flags = bytes[4]

        guard w > 0, h > 0, w <= 4096, h <= 4096 else {
            return false
        }

        if (flags & 0x02) != 0 {
            let rx = Int((UInt16(bytes[5]) << 8) | UInt16(bytes[6]))
            let ry = Int((UInt16(bytes[7]) << 8) | UInt16(bytes[8]))
            let rw = Int((UInt16(bytes[9]) << 8) | UInt16(bytes[10]))
            let rh = Int((UInt16(bytes[11]) << 8) | UInt16(bytes[12]))
            guard rw > 0, rh > 0, rx + rw <= w, ry + rh <= h, packet.count > 13 else {
                return false
            }

            let jpegData = packet.subdata(in: 13..<packet.count) as CFData
            guard let src = CGImageSourceCreateWithData(jpegData, nil),
                  let cgImg = CGImageSourceCreateImageAtIndex(src, 0, nil),
                  cgImg.width == rw, cgImg.height == rh else {
                return false
            }

            var rectBuf = [UInt8](repeating: 0, count: rw * rh * 4)
            let cs = CGColorSpaceCreateDeviceRGB()
            let bitmapInfo = CGBitmapInfo.byteOrder32Little.rawValue | CGImageAlphaInfo.noneSkipFirst.rawValue
            let drawn = rectBuf.withUnsafeMutableBytes { rptr -> Bool in
                guard let ctx = CGContext(
                    data: rptr.baseAddress,
                    width: rw,
                    height: rh,
                    bitsPerComponent: 8,
                    bytesPerRow: rw * 4,
                    space: cs,
                    bitmapInfo: bitmapInfo
                ) else {
                    return false
                }
                ctx.interpolationQuality = .none
                ctx.draw(cgImg, in: CGRect(x: 0, y: 0, width: rw, height: rh))
                return true
            }
            guard drawn else { return false }

            let expectedSize = w * h * 4
            if (flags & 1) != 0 || width != w || height != h || bgra.count != expectedSize {
                width = w
                height = h
                bgra = Data(repeating: 0, count: expectedSize)
            }

            return bgra.withUnsafeMutableBytes { framePtr -> Bool in
                guard let frameBase = framePtr.bindMemory(to: UInt8.self).baseAddress else { return false }
                rectBuf.withUnsafeBufferPointer { sbuf in
                    guard let srcBase = sbuf.baseAddress else { return }
                    let rowBytes = rw * 4
                    for r in 0..<rh {
                        let dstOffset = ((ry + r) * w + rx) * 4
                        let srcOffset = r * rowBytes
                        memcpy(frameBase + dstOffset, srcBase + srcOffset, rowBytes)
                    }
                }
                return true
            }
        }

        let ts = Int((UInt16(bytes[5]) << 8) | UInt16(bytes[6]))
        let count = Int((UInt16(bytes[7]) << 8) | UInt16(bytes[8]))
        let rawLen = (UInt32(bytes[9]) << 24) |
                     (UInt32(bytes[10]) << 16) |
                     (UInt32(bytes[11]) << 8) |
                     UInt32(bytes[12])

        guard ts > 0, rawLen > 0, rawLen <= 64 * 1024 * 1024 else {
            return false
        }

        var raw = [UInt8](repeating: 0, count: Int(rawLen))
        var dstLen = uLongf(rawLen)
        let zrc = bytes.withUnsafeBufferPointer { srcBuf -> Int32 in
            guard let base = srcBuf.baseAddress else { return Z_DATA_ERROR }
            return raw.withUnsafeMutableBufferPointer { dstBuf in
                uncompress(dstBuf.baseAddress, &dstLen, base + 13, uLong(bytes.count - 13))
            }
        }
        guard zrc == Z_OK, Int(dstLen) == Int(rawLen) else { return false }

        let expectedSize = w * h * 4
        if (flags & 1) != 0 || width != w || height != h || bgra.count != expectedSize {
            width = w
            height = h
            bgra = Data(repeating: 0, count: expectedSize)
        }

        let cols = (w + ts - 1) / ts
        let rows = (h + ts - 1) / ts
        var roff = 0
        let ok = bgra.withUnsafeMutableBytes { framePtr -> Bool in
            guard let frameBase = framePtr.bindMemory(to: UInt8.self).baseAddress else { return false }
            for _ in 0..<count {
                guard roff + 4 <= raw.count else { return false }
                let tx = Int((UInt16(raw[roff]) << 8) | UInt16(raw[roff + 1]))
                let ty = Int((UInt16(raw[roff + 2]) << 8) | UInt16(raw[roff + 3]))
                roff += 4
                guard tx < cols, ty < rows else { return false }
                let x0 = tx * ts
                let y0 = ty * ts
                let tw = min(ts, w - x0)
                let th = min(ts, h - y0)
                let tileBytes = tw * th * 4
                guard roff + tileBytes <= raw.count else { return false }
                for r in 0..<th {
                    let dstOffset = ((y0 + r) * w + x0) * 4
                    let srcOffset = roff + r * tw * 4
                    raw.withUnsafeBufferPointer { rbuf in
                        if let srcBase = rbuf.baseAddress {
                            memcpy(frameBase + dstOffset, srcBase + srcOffset, tw * 4)
                        }
                    }
                }
                roff += tileBytes
            }
            return true
        }
        return ok
    }
}
