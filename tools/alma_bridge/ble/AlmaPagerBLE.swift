// AlmaPagerBLE: CoreBluetooth central helper for the Alma Pager bridge.
//
// Built on demand by lib/ble_helper.mjs with `swiftc -O`; no third-party
// dependencies. It scans for the Alma Pager GATT service, connects to one card
// (a remembered peripheral first, otherwise the strongest signal), subscribes
// to TX, and relays the raw byte stream to Node over stdio as
// newline-delimited JSON:
//
//   helper -> node  {"ev":"state","bt":"poweredOn","scanning":true}
//                   {"ev":"connected","id":"<UUID>","name":"AlmaPager-1A2B","mtu":185,"write":"without-response"}
//                   {"ev":"data","b64":"..."}
//                   {"ev":"disconnected","id":"<UUID>","reason":"...","linked":true}
//                   {"ev":"log","level":"info|warn|error|debug","msg":"..."}
//   node -> helper  {"cmd":"write","b64":"..."}   queue bytes for RX (chunked here)
//                   {"cmd":"disconnect"}          drop the link, then rescan
//                   {"cmd":"scan"}                rescan now (when idle)
//                   {"cmd":"ignore","id":"<UUID>"} never pick this peripheral again
//                   {"cmd":"prefer","ids":["<UUID>"]} reconnect preference
//
// The helper never logs payload bytes. It exits when stdin closes.

import CoreBluetooth
import Foundation

let helperVersion = "2.0"
let serviceUUID = CBUUID(string: "A1A70001-5D8F-4C1E-9B7A-0A1A2A3A4A5A")
let rxUUID = CBUUID(string: "A1A70002-5D8F-4C1E-9B7A-0A1A2A3A4A5A")
let txUUID = CBUUID(string: "A1A70003-5D8F-4C1E-9B7A-0A1A2A3A4A5A")
let maxQueuedBytes = 256 * 1024

// MARK: - Output

enum Out {
    static let lock = NSLock()

    static func emit(_ obj: [String: Any]) {
        guard let data = try? JSONSerialization.data(withJSONObject: obj, options: []) else { return }
        lock.lock()
        defer { lock.unlock() }
        FileHandle.standardOutput.write(data + Data([0x0A]))
    }

    static func log(_ level: String, _ msg: String) {
        emit(["ev": "log", "level": level, "msg": msg])
    }
}

// MARK: - Write queue (pure, covered by --self-test)

struct WriteQueue {
    private(set) var buffer = Data()

    var isEmpty: Bool { buffer.isEmpty }
    var count: Int { buffer.count }

    mutating func append(_ data: Data) { buffer.append(data) }

    mutating func take(_ max: Int) -> Data {
        let n = Swift.min(Swift.max(1, max), buffer.count)
        let chunk = Data(buffer.prefix(n))
        buffer.removeFirst(n)
        return chunk
    }

    mutating func clear() { buffer.removeAll(keepingCapacity: false) }
}

// MARK: - Options

struct Options {
    var nameFilter: String?
    var preferred: [String] = []
    var scanWindowMs = 1500
    var linkTimeoutMs = 60_000
    var selfTest = false
    var version = false

    static func parse(_ args: [String]) -> Options {
        var o = Options()
        var i = 1
        func value() -> String? {
            i += 1
            return i < args.count ? args[i] : nil
        }
        while i < args.count {
            switch args[i] {
            case "--name": o.nameFilter = value()
            case "--prefer": o.preferred = (value() ?? "").split(separator: ",").map(String.init)
            case "--scan-window-ms": o.scanWindowMs = Int(value() ?? "") ?? o.scanWindowMs
            case "--link-timeout-ms": o.linkTimeoutMs = Int(value() ?? "") ?? o.linkTimeoutMs
            case "--self-test": o.selfTest = true
            case "--version": o.version = true
            default: Out.log("warn", "unknown argument \(args[i])")
            }
            i += 1
        }
        return o
    }
}

func stateName(_ s: CBManagerState) -> String {
    switch s {
    case .poweredOn: return "poweredOn"
    case .poweredOff: return "poweredOff"
    case .unauthorized: return "unauthorized"
    case .unsupported: return "unsupported"
    case .resetting: return "resetting"
    case .unknown: return "unknown"
    @unknown default: return "unknown"
    }
}

// MARK: - Central

final class Central: NSObject, CBCentralManagerDelegate, CBPeripheralDelegate {
    private var central: CBCentralManager!
    private let opts: Options
    private var preferred: Set<UUID>
    private var ignored = Set<UUID>()
    private var candidates: [UUID: (peripheral: CBPeripheral, rssi: Int, name: String)] = [:]
    private var windowTimer: DispatchWorkItem?
    private var linkTimer: DispatchWorkItem?
    private var rescanTimer: DispatchWorkItem?
    private var stallTimer: DispatchWorkItem?

    private var peripheral: CBPeripheral?
    private var peripheralName = ""
    private var rx: CBCharacteristic?
    private var tx: CBCharacteristic?
    private var linkUp = false
    private var queue = WriteQueue()
    private var writeType: CBCharacteristicWriteType = .withoutResponse
    private var awaitingResponse = false
    private var notifyRetries = 0
    private var backoff = 1.0
    private var scanning = false

    init(opts: Options) {
        self.opts = opts
        self.preferred = Set(opts.preferred.compactMap { UUID(uuidString: $0) })
        super.init()
        central = CBCentralManager(delegate: self, queue: .main)
    }

    // MARK: commands from Node

    func handle(line: String) {
        guard let data = line.data(using: .utf8),
              let obj = try? JSONSerialization.jsonObject(with: data) as? [String: Any],
              let cmd = obj["cmd"] as? String else {
            Out.log("warn", "ignoring malformed command")
            return
        }
        switch cmd {
        case "write":
            guard let b64 = obj["b64"] as? String, let bytes = Data(base64Encoded: b64) else {
                Out.log("warn", "write: bad base64")
                return
            }
            guard linkUp else {
                Out.log("debug", "write dropped: no link")
                return
            }
            if queue.count + bytes.count > maxQueuedBytes {
                Out.log("error", "write queue overflow; dropping the link")
                drop(reason: "write queue overflow")
                return
            }
            queue.append(bytes)
            pump()
        case "disconnect":
            drop(reason: "requested by bridge")
        case "scan":
            if peripheral == nil {
                backoff = 1
                rescanTimer?.cancel()
                stopScan()
                startScan()
            }
        case "ignore":
            if let s = obj["id"] as? String, let id = UUID(uuidString: s) {
                ignored.insert(id)
                preferred.remove(id)
                if peripheral?.identifier == id { drop(reason: "ignored by bridge") }
            }
        case "prefer":
            if let ids = obj["ids"] as? [String] {
                preferred = Set(ids.compactMap { UUID(uuidString: $0) }).subtracting(ignored)
            }
        default:
            Out.log("warn", "unknown command \(cmd)")
        }
    }

    // MARK: scanning

    private func emitState() {
        Out.emit(["ev": "state", "bt": stateName(central.state), "scanning": scanning])
    }

    private func startScan() {
        guard central.state == .poweredOn, peripheral == nil, !scanning else { return }
        candidates.removeAll()
        // A bonded card may already be connected at the system level and then
        // stops advertising; pick it up directly.
        for p in central.retrieveConnectedPeripherals(withServices: [serviceUUID]) where !ignored.contains(p.identifier) {
            let name = p.name ?? ""
            if let f = opts.nameFilter, !name.contains(f) { continue }
            Out.log("info", "card \(name.isEmpty ? p.identifier.uuidString : name) is already connected to macOS")
            connect(p, name: name)
            return
        }
        central.scanForPeripherals(withServices: [serviceUUID], options: [CBCentralManagerScanOptionAllowDuplicatesKey: false])
        scanning = true
        emitState()
        Out.log("info", "scanning for Alma Pager cards")
    }

    private func stopScan() {
        windowTimer?.cancel()
        windowTimer = nil
        if scanning {
            central.stopScan()
            scanning = false
            emitState()
        }
    }

    private func scheduleRescan() {
        rescanTimer?.cancel()
        let delay = backoff
        backoff = Swift.min(backoff * 2, 30)
        let work = DispatchWorkItem { [weak self] in self?.startScan() }
        rescanTimer = work
        Out.log("debug", String(format: "rescan in %.0f s", delay))
        DispatchQueue.main.asyncAfter(deadline: .now() + delay, execute: work)
    }

    func centralManagerDidUpdateState(_ c: CBCentralManager) {
        if c.state != .poweredOn {
            scanning = false
            if peripheral != nil { reset(reason: "Bluetooth \(stateName(c.state))") }
        }
        emitState()
        switch c.state {
        case .poweredOn:
            startScan()
        case .unauthorized:
            Out.log("error", "Bluetooth permission denied. Allow the terminal app in System Settings > Privacy & Security > Bluetooth, then restart the bridge.")
        case .poweredOff:
            Out.log("error", "Bluetooth is off. Turn it on in Control Center or System Settings > Bluetooth.")
        case .unsupported:
            Out.log("error", "This Mac does not support Bluetooth LE central mode.")
        default:
            break
        }
    }

    func centralManager(_ c: CBCentralManager, didDiscover p: CBPeripheral, advertisementData: [String: Any], rssi RSSI: NSNumber) {
        guard peripheral == nil, !ignored.contains(p.identifier) else { return }
        let name = (advertisementData[CBAdvertisementDataLocalNameKey] as? String) ?? p.name ?? ""
        if let f = opts.nameFilter, !name.contains(f) { return }
        var rssi = RSSI.intValue
        if rssi == 127 { rssi = -127 } // 127 means "not available"
        Out.log("debug", "found \(name.isEmpty ? "?" : name) \(p.identifier.uuidString) rssi \(rssi)")
        if preferred.contains(p.identifier) {
            connect(p, name: name)
            return
        }
        candidates[p.identifier] = (p, rssi, name)
        if windowTimer == nil {
            let work = DispatchWorkItem { [weak self] in self?.pickBest() }
            windowTimer = work
            DispatchQueue.main.asyncAfter(deadline: .now() + .milliseconds(opts.scanWindowMs), execute: work)
        }
    }

    private func pickBest() {
        windowTimer = nil
        guard peripheral == nil, let best = candidates.values.max(by: { $0.rssi < $1.rssi }) else { return }
        connect(best.peripheral, name: best.name)
    }

    // MARK: connection

    private func connect(_ p: CBPeripheral, name: String) {
        stopScan()
        candidates.removeAll()
        peripheral = p
        peripheralName = name.isEmpty ? (p.name ?? "") : name
        notifyRetries = 0
        p.delegate = self
        Out.log("info", "connecting to \(peripheralName.isEmpty ? p.identifier.uuidString : peripheralName)")
        central.connect(p, options: nil)
        let work = DispatchWorkItem { [weak self] in
            guard let self = self, self.peripheral === p, !self.linkUp else { return }
            self.drop(reason: "link setup timed out (pairing not confirmed?)")
        }
        linkTimer?.cancel()
        linkTimer = work
        DispatchQueue.main.asyncAfter(deadline: .now() + .milliseconds(opts.linkTimeoutMs), execute: work)
    }

    func centralManager(_ c: CBCentralManager, didConnect p: CBPeripheral) {
        guard p === peripheral else { return }
        Out.log("debug", "connected; discovering services")
        p.discoverServices([serviceUUID])
    }

    func centralManager(_ c: CBCentralManager, didFailToConnect p: CBPeripheral, error: Error?) {
        guard p === peripheral else { return }
        reset(reason: "connect failed: \(error?.localizedDescription ?? "unknown")")
        scheduleRescan()
    }

    func centralManager(_ c: CBCentralManager, didDisconnectPeripheral p: CBPeripheral, error: Error?) {
        guard p === peripheral else { return }
        let wasUp = linkUp
        reset(reason: error?.localizedDescription ?? "disconnected")
        if wasUp { backoff = 1 }
        scheduleRescan()
    }

    func peripheral(_ p: CBPeripheral, didDiscoverServices error: Error?) {
        guard p === peripheral else { return }
        guard error == nil, let service = p.services?.first(where: { $0.uuid == serviceUUID }) else {
            return drop(reason: "Alma Pager service not found: \(error?.localizedDescription ?? "missing")")
        }
        p.discoverCharacteristics([rxUUID, txUUID], for: service)
    }

    func peripheral(_ p: CBPeripheral, didDiscoverCharacteristicsFor service: CBService, error: Error?) {
        guard p === peripheral else { return }
        rx = service.characteristics?.first(where: { $0.uuid == rxUUID })
        tx = service.characteristics?.first(where: { $0.uuid == txUUID })
        guard error == nil, let rx = rx, let tx = tx else {
            return drop(reason: "RX/TX characteristics not found: \(error?.localizedDescription ?? "missing")")
        }
        if rx.properties.contains(.writeWithoutResponse) {
            writeType = .withoutResponse
        } else if rx.properties.contains(.write) {
            writeType = .withResponse
            Out.log("warn", "RX has no write-without-response; using write with response")
        } else {
            return drop(reason: "RX characteristic is not writable")
        }
        // TX requires encryption: the first subscription triggers macOS pairing
        // (passkey shown on the card, typed into the macOS dialog).
        p.setNotifyValue(true, for: tx)
    }

    func peripheral(_ p: CBPeripheral, didUpdateNotificationStateFor ch: CBCharacteristic, error: Error?) {
        guard p === peripheral, ch.uuid == txUUID else { return }
        if let error = error {
            notifyRetries += 1
            if notifyRetries > 6 { return drop(reason: "cannot subscribe to TX: \(error.localizedDescription)") }
            Out.log("warn", "subscribing to TX failed (\(error.localizedDescription)); waiting for pairing, retry \(notifyRetries)")
            DispatchQueue.main.asyncAfter(deadline: .now() + 2) { [weak self] in
                guard let self = self, self.peripheral === p, !self.linkUp, let tx = self.tx else { return }
                p.setNotifyValue(true, for: tx)
            }
            return
        }
        guard ch.isNotifying, !linkUp else { return }
        markLinkUp(p)
    }

    private func markLinkUp(_ p: CBPeripheral) {
        guard !linkUp else { return }
        linkUp = true
        linkTimer?.cancel()
        linkTimer = nil
        backoff = 1
        let mtu = p.maximumWriteValueLength(for: .withoutResponse) + 3
        Out.emit([
            "ev": "connected",
            "id": p.identifier.uuidString,
            "name": peripheralName,
            "mtu": mtu,
            "write": writeType == .withoutResponse ? "without-response" : "with-response",
        ])
    }

    func peripheral(_ p: CBPeripheral, didUpdateValueFor ch: CBCharacteristic, error: Error?) {
        guard p === peripheral, ch.uuid == txUUID else { return }
        if let error = error {
            Out.log("warn", "TX notification error: \(error.localizedDescription)")
            return
        }
        guard linkUp, let value = ch.value, !value.isEmpty else { return }
        Out.emit(["ev": "data", "b64": value.base64EncodedString()])
    }

    // MARK: writing

    private func pump() {
        guard linkUp, let p = peripheral, let rx = rx else { return }
        while !queue.isEmpty {
            let max = p.maximumWriteValueLength(for: writeType)
            if writeType == .withoutResponse {
                guard p.canSendWriteWithoutResponse else {
                    armStallTimer()
                    return // resumed by peripheralIsReady(toSendWriteWithoutResponse:)
                }
                p.writeValue(queue.take(max), for: rx, type: .withoutResponse)
            } else {
                guard !awaitingResponse else { return } // resumed by didWriteValueFor
                awaitingResponse = true
                p.writeValue(queue.take(max), for: rx, type: .withResponse)
                return
            }
        }
        stallTimer?.cancel()
        stallTimer = nil
    }

    /// If write-without-response stays blocked, fall back to acknowledged writes.
    private func armStallTimer() {
        guard stallTimer == nil else { return }
        let work = DispatchWorkItem { [weak self] in
            guard let self = self else { return }
            self.stallTimer = nil
            guard self.linkUp, let p = self.peripheral, let rx = self.rx, !self.queue.isEmpty else { return }
            if !p.canSendWriteWithoutResponse && rx.properties.contains(.write) && self.writeType == .withoutResponse {
                Out.log("warn", "write-without-response stalled; falling back to write with response")
                self.writeType = .withResponse
            }
            self.pump()
        }
        stallTimer = work
        DispatchQueue.main.asyncAfter(deadline: .now() + 2, execute: work)
    }

    func peripheralIsReady(toSendWriteWithoutResponse p: CBPeripheral) {
        guard p === peripheral else { return }
        pump()
    }

    func peripheral(_ p: CBPeripheral, didWriteValueFor ch: CBCharacteristic, error: Error?) {
        guard p === peripheral else { return }
        awaitingResponse = false
        if let error = error { Out.log("warn", "RX write failed: \(error.localizedDescription)") }
        pump()
    }

    // MARK: teardown

    /// Disconnect on purpose; the disconnect callback (or reset here) rescans.
    private func drop(reason: String) {
        guard let p = peripheral else { return }
        if p.state == .connected || p.state == .connecting {
            central.cancelPeripheralConnection(p)
        }
        reset(reason: reason)
        scheduleRescan()
    }

    private func reset(reason: String) {
        guard let p = peripheral else { return }
        let wasUp = linkUp
        peripheral = nil
        rx = nil
        tx = nil
        linkUp = false
        awaitingResponse = false
        queue.clear()
        linkTimer?.cancel()
        linkTimer = nil
        stallTimer?.cancel()
        stallTimer = nil
        Out.emit(["ev": "disconnected", "id": p.identifier.uuidString, "reason": reason, "linked": wasUp])
    }
}

// MARK: - Self-test (no Bluetooth access)

func selfTest() -> Bool {
    var q = WriteQueue()
    var input = Data()
    for i in 0..<1000 { input.append(UInt8(i % 251)) }
    q.append(input.prefix(400))
    q.append(input.suffix(from: 400))
    var out = Data()
    var chunks = 0
    while !q.isEmpty {
        let c = q.take(182)
        if c.count > 182 { return false }
        out.append(c)
        chunks += 1
    }
    let roundTrip = (try? JSONSerialization.data(withJSONObject: ["b64": input.base64EncodedString()]))
        .flatMap { try? JSONSerialization.jsonObject(with: $0) as? [String: String] }
        .flatMap { $0["b64"] }
        .flatMap { Data(base64Encoded: $0) }
    return out == input && chunks == 6 && roundTrip == input && serviceUUID.uuidString == "A1A70001-5D8F-4C1E-9B7A-0A1A2A3A4A5A"
}

// MARK: - Main

let options = Options.parse(CommandLine.arguments)
if options.version {
    Out.emit(["ev": "version", "version": helperVersion])
    exit(0)
}
if options.selfTest {
    let ok = selfTest()
    Out.emit(["ev": "selftest", "ok": ok, "version": helperVersion])
    exit(ok ? 0 : 1)
}

let app = Central(opts: options)

let reader = Thread {
    while let line = readLine(strippingNewline: true) {
        if line.isEmpty { continue }
        DispatchQueue.main.async { app.handle(line: line) }
    }
    DispatchQueue.main.async { exit(0) } // stdin closed: the bridge went away
}
reader.start()

Out.log("debug", "AlmaPagerBLE \(helperVersion) started")
RunLoop.main.run()
