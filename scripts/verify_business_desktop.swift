import AppKit

@main
struct Check {
    static func main() throws {
        let app = NSApplication.shared
        app.setActivationPolicy(.accessory)
        let inbox = Inbox()
        let png = URL(fileURLWithPath: CommandLine.arguments[2])
        let start = DispatchTime.now().uptimeNanoseconds
        var sent = start
        var pages = 0
        func click(_ id: String) {
            let button = inbox.buttons[id]!
            precondition(button.isEnabled)
            button.performClick(nil)
        }
        func type(_ name: String) {
            precondition(inbox.window.makeFirstResponder(inbox.name))
            let editor = inbox.name.currentEditor() as! NSTextView
            editor.selectAll(nil)
            editor.insertText(name, replacementRange: editor.selectedRange())
            precondition(inbox.name.stringValue == name)
        }
        inbox.verify = { frame in
            inbox.window.displayIfNeeded()
            let now = DispatchTime.now().uptimeNanoseconds
            print("frame=\(frame.sequence) pending=\(frame.pending) elapsedNs=\(now - start)")
            precondition(inbox.window.isVisible && frame.count == 100000)
            precondition(inbox.rows.filter { !$0.isHidden }.count == 10)
            switch frame.sequence {
            case 0:
                precondition(frame.end == 100000 && frame.unread == "0 unread")
                click("save")
            case 2:
                precondition(inbox.status.stringValue.hasPrefix("Use 1"))
                type("Lin 林")
                click("save")
            case 4:
                precondition(inbox.status.stringValue == "Saved · Lin 林")
                type(" Bad")
                click("save")
            case 6:
                precondition(inbox.status.stringValue.hasPrefix("Use 1"))
                click("restore")
            case 7:
                precondition(inbox.name.stringValue == "Lin 林")
                click("previous")
            case 8:
                precondition(inbox.position.stringValue == "99981 – 99990 of 100000")
                click("refresh")
                click("reopen")
            case 10:
                precondition(inbox.unread.stringValue == "0 unread")
                click("refresh")
                click("refresh")
            case 12:
                precondition(frame.pending == 3)
            case 13... where frame.pending == 0:
                precondition(inbox.unread.stringValue == "40 unread")
                // Time action submission through the corresponding display pass.
                // AppKit's physical button animation and panel scanout are excluded.
                if pages > 0 {
                    precondition(frame.end == (pages % 2 == 1 ? 100000 : 99990))
                    if pages > 2 { print("pageNs=\(now - sent)") }
                }
                if pages < 26 {
                    let button = inbox.buttons[pages % 2 == 0 ? "next" : "previous"]!
                    precondition(button.isEnabled)
                    pages += 1
                    sent = DispatchTime.now().uptimeNanoseconds
                    precondition(button.sendAction(button.action!, to: button.target))
                    return
                }
                let view = inbox.window.contentView!
                inbox.window.displayIfNeeded()
                let bitmap = view.bitmapImageRepForCachingDisplay(in: view.bounds)!
                view.cacheDisplay(in: view.bounds, to: bitmap)
                let image = bitmap.representation(using: .png, properties: [:])!
                try! image.write(to: png)
                print("PASS frame=\(frame.sequence) pixels=\(bitmap.pixelsWide)x\(bitmap.pixelsHigh)")
                inbox.window.performClose(nil)
            default: break
            }
        }
        try inbox.run(CommandLine.arguments[1])
        app.run()
    }
}
