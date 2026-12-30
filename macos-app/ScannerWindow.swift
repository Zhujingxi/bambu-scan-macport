import AppKit
import UniformTypeIdentifiers

@MainActor
final class ScannerWindow: NSWindowController {
    private let sessionStart: () -> Date?
    private let report = NSTextView()
    private let refresh = NSButton(title: "Refresh", target: nil, action: nil)
    private let export = NSButton(title: "Export Scan CSV…", target: nil, action: nil)
    private let status = NSTextField(labelWithString: "")
    private var csv: String?

    init(sessionStart: @escaping () -> Date?) {
        self.sessionStart = sessionStart
        let window = NSWindow(contentRect: NSRect(x: 0, y: 0, width: 560, height: 428),
                              styleMask: [.titled, .closable, .miniaturizable, .resizable],
                              backing: .buffered, defer: false)
        window.title = "Scanner Diagnostics"
        window.minSize = NSSize(width: 460, height: 300)
        window.isReleasedWhenClosed = false
        window.center()
        super.init(window: window)

        guard let content = window.contentView else { return }
        let scroll = NSScrollView(frame: content.bounds)
        scroll.hasVerticalScroller = true
        scroll.drawsBackground = false
        report.drawsBackground = false
        report.isEditable = false
        report.textContainerInset = NSSize(width: 16, height: 16)
        report.isHorizontallyResizable = false
        report.isVerticallyResizable = true
        report.frame = NSRect(origin: .zero, size: scroll.contentSize)
        report.maxSize = NSSize(width: CGFloat.greatestFiniteMagnitude, height: CGFloat.greatestFiniteMagnitude)
        report.autoresizingMask = [.width]
        report.textContainer?.containerSize = NSSize(width: scroll.contentSize.width, height: CGFloat.greatestFiniteMagnitude)
        report.textContainer?.widthTracksTextView = true
        scroll.documentView = report

        refresh.target = self
        refresh.action = #selector(reload)
        refresh.keyEquivalent = "r"
        export.target = self
        export.action = #selector(exportCSV)
        status.font = .systemFont(ofSize: NSFont.smallSystemFontSize)
        status.textColor = .secondaryLabelColor
        let controls = NSStackView(views: [status, NSView(), export, refresh])
        controls.spacing = 8
        for view in [scroll, controls] {
            view.translatesAutoresizingMaskIntoConstraints = false
            content.addSubview(view)
        }
        NSLayoutConstraint.activate([
            scroll.topAnchor.constraint(equalTo: content.topAnchor),
            scroll.leadingAnchor.constraint(equalTo: content.leadingAnchor),
            scroll.trailingAnchor.constraint(equalTo: content.trailingAnchor),
            scroll.bottomAnchor.constraint(equalTo: controls.topAnchor, constant: -8),
            controls.leadingAnchor.constraint(equalTo: content.leadingAnchor, constant: 20),
            controls.trailingAnchor.constraint(equalTo: content.trailingAnchor, constant: -18),
            controls.bottomAnchor.constraint(equalTo: content.bottomAnchor, constant: -16)
        ])
    }

    @available(*, unavailable)
    required init?(coder: NSCoder) { fatalError() }

    func present() {
        NSApp.activate(ignoringOtherApps: true)
        showWindow(nil)
        reload()
    }

    @objc private func reload() {
        guard refresh.isEnabled else { return }
        refresh.isEnabled = false
        export.isEnabled = false
        status.stringValue = "Reading scanner status…"
        let start = sessionStart()
        DispatchQueue.global(qos: .userInitiated).async {
            let paths = AppPaths.shared
            let connection = ScannerDiagnostics.report(logURL: paths.logsDir.appendingPathComponent("wine.log"),
                                                       since: start)
            let quality = ScanQualityReport.load(base: paths.baseDir)
            DispatchQueue.main.async {
                self.refresh.isEnabled = true
                if start != self.sessionStart() {
                    self.reload()
                    return
                }
                self.csv = quality.csv
                self.export.isEnabled = quality.csv != nil
                self.status.stringValue = "Updated " + Date().formatted(date: .omitted, time: .standard)
                self.display(connection: connection, quality: quality.summary)
            }
        }
    }

    private func display(connection: String, quality: String) {
        let text = NSMutableAttributedString(string: "")
        let style = NSMutableParagraphStyle()
        style.paragraphSpacing = 5
        for (title, body) in [("Connection", connection), ("Scan quality", quality)] {
            if text.length > 0 { text.append(NSAttributedString(string: "\n\n")) }
            text.append(NSAttributedString(string: title + "\n", attributes: [
                .font: NSFont.systemFont(ofSize: 15, weight: .semibold)
            ]))
            text.append(NSAttributedString(string: body, attributes: [.font: NSFont.systemFont(ofSize: 13)]))
        }
        text.addAttributes([.paragraphStyle: style, .foregroundColor: NSColor.labelColor],
                           range: NSRange(location: 0, length: text.length))
        report.textStorage?.setAttributedString(text)
        report.scrollToBeginningOfDocument(nil)
    }

    @objc private func exportCSV() {
        guard let window, let csv else { return }
        let panel = NSSavePanel()
        panel.allowedContentTypes = [.commaSeparatedText]
        panel.nameFieldStringValue = "Scan quality.csv"
        panel.beginSheetModal(for: window) { response in
            guard response == .OK, let url = panel.url else { return }
            do {
                try csv.write(to: url, atomically: true, encoding: .utf8)
            } catch {
                NSAlert(error: error).runModal()
            }
        }
    }
}
