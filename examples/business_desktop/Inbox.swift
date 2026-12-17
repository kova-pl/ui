// A standalone AppKit adapter. The Kova process owns all application state.
// One command produces one frame. Only displayed activity rows cross the pipe.
import AppKit

final class Canvas: NSView {
    override var isOpaque: Bool { true }
    override func draw(_ dirtyRect: NSRect) {
        NSColor.windowBackgroundColor.setFill()
        dirtyRect.fill()
    }
}

struct Frame {
    let sequence, pending, first, end, count: Int
    let draft, save, status, restore, unread: String
    let rows: [(Int, String)]

    static func take(_ lines: inout [String]) -> Frame? {
        guard let header = lines.first else { return nil }
        let fields = header.split(separator: " ")
        let numbers = fields.dropFirst().compactMap { Int($0) }
        precondition(fields.first == "frame" && numbers.count == 5)
        let size = numbers[3] - numbers[2]
        precondition((0...16).contains(size))
        guard lines.count >= 6 + size else { return nil }
        let rows = lines[6..<(6 + size)].map { row -> (Int, String) in
            let pieces = row.split(separator: " ", maxSplits: 1)
            return (Int(pieces[0])!, String(pieces[1]))
        }
        defer { lines.removeFirst(6 + size) }
        return Frame(sequence: numbers[0], pending: numbers[1], first: numbers[2],
                     end: numbers[3], count: numbers[4], draft: lines[1], save: lines[2],
                     status: lines[3], restore: lines[4], unread: lines[5], rows: rows)
    }
}

final class Inbox: NSObject, NSWindowDelegate {
    let process = Process()
    let input = Pipe(), output = Pipe()
    let window = NSWindow(contentRect: NSRect(x: 0, y: 0, width: 700, height: 600),
                          styleMask: [.titled, .closable, .miniaturizable],
                          backing: .buffered, defer: false)
    let name = NSTextField()
    let unread = NSTextField(labelWithString: "Loading…")
    let status = NSTextField(labelWithString: "")
    let position = NSTextField(labelWithString: "")
    var buttons = [String: NSButton]()
    var rows = [NSTextField]()
    var sequence = -1
    var pending = 0
    var lastSent = 0
    var closing = false
    var verify: ((Frame) -> Void)?
    var bytes = Data()
    var lines: [String] = []

    func setup() {
        window.title = "Kova • Business desktop"
        window.delegate = self
        window.isReleasedWhenClosed = false
        let root = Canvas(frame: window.contentView!.bounds)
        window.contentView = root
        func place(_ view: NSView, _ x: Int, _ top: Int, _ width: Int, _ height: Int) {
            view.frame = NSRect(x: x, y: 600 - top - height, width: width, height: height)
            root.addSubview(view)
        }
        func heading(_ title: String, _ y: Int) {
            let label = NSTextField(labelWithString: title)
            label.font = .systemFont(ofSize: 19, weight: .semibold)
            place(label, 28, y, 248, 26)
        }
        func button(_ id: String, _ title: String, _ x: Int, _ y: Int) {
            let view = NSButton(title: title, target: self, action: #selector(click(_:)))
            view.identifier = NSUserInterfaceItemIdentifier(id)
            view.isEnabled = false
            place(view, x, y, 104, 32)
            buttons[id] = view
        }
        for y in [83, 222] {
            let line = NSBox()
            line.boxType = .separator
            place(line, 28, y, 644, 2)
        }
        heading("Inbox", 30)
        unread.font = .systemFont(ofSize: 17, weight: .medium)
        unread.textColor = .systemBlue
        place(unread, 118, 32, 220, 25)
        button("refresh", "Refresh", 463, 27)
        button("reopen", "Reopen", 573, 27)
        heading("Profile", 102)
        name.placeholderString = "Display name"
        name.target = self
        (name.cell as? NSTextFieldCell)?.sendsActionOnEndEditing = false
        name.action = #selector(save)
        name.isEnabled = false
        place(name, 28, 143, 421, 25)
        button("restore", "Restore", 463, 139)
        button("save", "Save", 573, 139)
        status.textColor = .secondaryLabelColor
        place(status, 28, 180, 630, 22)
        heading("Activity", 245)
        position.textColor = .secondaryLabelColor
        place(position, 132, 249, 320, 20)
        button("previous", "Previous", 463, 242)
        button("next", "Next", 573, 242)
        for _ in 0..<16 {
            let label = NSTextField(wrappingLabelWithString: "")
            label.font = .monospacedSystemFont(ofSize: 13, weight: .regular)
            label.isHidden = true
            root.addSubview(label)
            rows.append(label)
        }
        window.center()
        window.makeKeyAndOrderFront(nil)
    }

    func run(_ executable: String) throws {
        setup()
        process.executableURL = URL(fileURLWithPath: executable)
        process.standardInput = input
        process.standardOutput = output
        try process.run()
        // Wait for Kova on a private queue. AppKit never waits for a worker.
        DispatchQueue.global().async { [self] in
            while true {
                let packet = output.fileHandleForReading.availableData
                if packet.isEmpty { break }
                DispatchQueue.main.async { self.receive(packet) }
            }
            process.waitUntilExit()
            DispatchQueue.main.async {
                precondition(self.closing && self.process.terminationStatus == 0, "Kova exited unexpectedly")
                NSApp.terminate(nil)
            }
        }
    }

    func receive(_ packet: Data) {
        guard !closing else { return }
        bytes.append(packet)
        while let end = bytes.firstIndex(of: 10) {
            lines.append(String(decoding: bytes[..<end], as: UTF8.self))
            bytes.removeSubrange(...end)
        }
        while let frame = Frame.take(&lines) {
            precondition(frame.sequence == sequence + 1)
            sequence = frame.sequence
            pending = frame.pending
            render(frame)
            verify?(frame)
            if frame.pending > 0 && lastSent == sequence {
                DispatchQueue.main.asyncAfter(deadline: .now() + .milliseconds(16)) { [self] in
                    if !closing && pending > 0 && sequence == frame.sequence && lastSent == sequence {
                        send("pump")
                    }
                }
            }
        }
    }

    var restoreAt = 0
    func render(_ frame: Frame) {
        if frame.sequence == restoreAt { name.stringValue = frame.draft }
        name.isEnabled = true
        for button in buttons.values { button.isEnabled = true }
        buttons["previous"]?.isEnabled = frame.first > 0
        buttons["next"]?.isEnabled = frame.end < frame.count
        buttons["save"]?.title = frame.save
        buttons["restore"]?.title = frame.restore
        status.stringValue = frame.status
        unread.stringValue = frame.unread
        position.stringValue = "\(frame.first + 1) – \(frame.end) of \(frame.count)"
        for row in rows { row.isHidden = true }
        var top = 302
        for (index, (units, text)) in frame.rows.enumerated() {
            let height = units * 20
            let row = rows[index]
            row.stringValue = "\(frame.first + index + 1)    \(text)"
            row.frame = NSRect(x: 28, y: 600 - top - height, width: 644, height: height)
            row.isHidden = false
            top += height
        }
    }

    func send(_ command: String, frames: Int = 1) {
        guard !closing else { return }
        lastSent += frames
        input.fileHandleForWriting.write(Data((command + "\n").utf8))
    }

    @objc func save() {
        let value = name.stringValue
        guard value.utf8.count < 4096 && !value.contains(where: \.isNewline) else {
            status.stringValue = "Use a single short line"
            return
        }
        send("edit\n\(value)\nsave", frames: 2)
    }

    @objc func click(_ button: NSButton) {
        let command = button.identifier!.rawValue
        if command == "save" { save(); return }
        if command == "restore" {
            name.abortEditing()
            restoreAt = lastSent + 1
        }
        send(command)
    }

    func windowWillClose(_ notification: Notification) {
        send("quit", frames: 0)
        closing = true
        input.fileHandleForWriting.closeFile()
    }
}
