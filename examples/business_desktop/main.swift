import AppKit

let app = NSApplication.shared
app.setActivationPolicy(.accessory)
precondition(CommandLine.arguments.count == 2, "Inbox <business_desktop>")
let inbox = Inbox()
try inbox.run(CommandLine.arguments[1])
app.run()
