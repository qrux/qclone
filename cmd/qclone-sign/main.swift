// qclone-sign signs qclone's file hashes with a key that lives in the Secure
// Enclave and can be used only after Touch ID. qclone runs it once per run
// and talks to it over a pipe; it isn't meant to be run by hand.
//
//   qclone-sign serve   create the key if there's none (once, ever), ask for
//                       Touch ID once, print "pub <hex>", then for each line
//                       of hex read from stdin, sign it and print "sig <hex>"
//                       (or "! <reason>"), until stdin closes
//   qclone-sign pub     print "pub <hex>" without asking for Touch ID
//
// The key: a P-256 key made by the Secure Enclave; its private half never
// leaves it. What's kept on disk is the enclave's own wrapped form of it,
// which only this Mac's enclave can use: by default
// ~/Library/Application Support/qclone/signing-key (QCLONE_SIGN_KEY moves
// it). "pub" is the public half in X9.63 form (04 || X || Y), in hex. A
// signature is ECDSA P-256 with SHA-256 over the bytes sent, as raw r || s
// (64 bytes), in hex.
//
// QCLONE_SIGN_SOFTWARE=1 uses a key made in memory instead, with no enclave
// and no Touch ID, so the tests can check the protocol and the formats.

import CryptoKit
import Foundation
import LocalAuthentication
import Security

func fail(_ msg: String) -> Never {
    FileHandle.standardOutput.write("! \(msg)\n".data(using: .utf8)!)
    exit(1)
}

func hex(_ d: Data) -> String { d.map { String(format: "%02x", $0) }.joined() }

func unhex(_ s: Substring) -> Data? {
    guard s.count % 2 == 0 else { return nil }
    var out = Data(capacity: s.count / 2)
    var i = s.startIndex
    while i < s.endIndex {
        let j = s.index(i, offsetBy: 2)
        guard let b = UInt8(s[i..<j], radix: 16) else { return nil }
        out.append(b)
        i = j
    }
    return out
}

let env = ProcessInfo.processInfo.environment
let keyURL: URL = {
    if let p = env["QCLONE_SIGN_KEY"], !p.isEmpty { return URL(fileURLWithPath: p) }
    let base = FileManager.default.homeDirectoryForCurrentUser
        .appendingPathComponent("Library/Application Support/qclone", isDirectory: true)
    return base.appendingPathComponent("signing-key")
}()
let software = env["QCLONE_SIGN_SOFTWARE"] == "1"

func accessControl() -> SecAccessControl {
    var err: Unmanaged<CFError>?
    guard let acl = SecAccessControlCreateWithFlags(
        nil, kSecAttrAccessibleWhenUnlockedThisDeviceOnly,
        [.privateKeyUsage, .biometryAny], &err)
    else { fail("access control: \(err!.takeRetainedValue())") }
    return acl
}

// loadOrCreate returns the wrapped key, making one the first time.
func loadOrCreate() -> Data {
    if let d = try? Data(contentsOf: keyURL) { return d }
    guard SecureEnclave.isAvailable else { fail("no Secure Enclave on this Mac") }
    do {
        let k = try SecureEnclave.P256.Signing.PrivateKey(accessControl: accessControl())
        try FileManager.default.createDirectory(
            at: keyURL.deletingLastPathComponent(), withIntermediateDirectories: true,
            attributes: [.posixPermissions: 0o700])
        try k.dataRepresentation.write(to: keyURL, options: [.withoutOverwriting])
        try FileManager.default.setAttributes([.posixPermissions: 0o600], ofItemAtPath: keyURL.path)
        return k.dataRepresentation
    } catch {
        fail("making the key: \(error)")
    }
}

let args = CommandLine.arguments.dropFirst()
guard let cmd = args.first, cmd == "serve" || cmd == "pub" else {
    FileHandle.standardError.write("usage: qclone-sign serve|pub (run by qclone)\n".data(using: .utf8)!)
    exit(2)
}

var sign: (Data) throws -> Data
if software {
    let k = P256.Signing.PrivateKey()
    print("pub " + hex(k.publicKey.x963Representation))
    if cmd == "pub" { exit(0) }
    sign = { try k.signature(for: $0).rawRepresentation }
} else {
    let blob = loadOrCreate()
    if cmd == "pub" {
        do {
            let k = try SecureEnclave.P256.Signing.PrivateKey(dataRepresentation: blob)
            print("pub " + hex(k.publicKey.x963Representation))
            exit(0)
        } catch { fail("reading the key: \(error)") }
    }
    // One Touch ID for the whole run: the context, once it has been
    // evaluated for signing, is handed to the key and reused.
    let ctx = LAContext()
    let reason = "sign the hashes of the files it copies"
    let done = DispatchSemaphore(value: 0)
    var ok = false
    var why: Error?
    ctx.evaluateAccessControl(accessControl(), operation: .useKeySign, localizedReason: reason) { s, e in
        ok = s
        why = e
        done.signal()
    }
    done.wait()
    if !ok { fail("Touch ID: \(why.map { "\($0)" } ?? "declined")") }
    let k: SecureEnclave.P256.Signing.PrivateKey
    do {
        k = try SecureEnclave.P256.Signing.PrivateKey(dataRepresentation: blob, authenticationContext: ctx)
    } catch { fail("reading the key: \(error)") }
    print("pub " + hex(k.publicKey.x963Representation))
    sign = { try k.signature(for: $0).rawRepresentation }
}
setvbuf(stdout, nil, _IOLBF, 0)
while let line = readLine(strippingNewline: true) {
    guard let msg = unhex(Substring(line)), !msg.isEmpty else {
        print("! not hex")
        continue
    }
    do {
        print("sig " + hex(try sign(msg)))
    } catch {
        print("! \(error)")
    }
}
