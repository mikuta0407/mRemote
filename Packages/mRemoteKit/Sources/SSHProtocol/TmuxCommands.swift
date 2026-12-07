import Foundation
import SessionCore

/// The shell commands that find tmux on a host and go into its sessions
/// (docs/ssh-design.md section 16.4).
public enum TmuxCommands {
    /// Where tmux tends to live when a non-interactive shell's PATH lacks
    /// it: Homebrew on Apple silicon and Intel, MacPorts, a user's own.
    private static let extraPath = "/opt/homebrew/bin:/usr/local/bin:/opt/local/bin:$HOME/.local/bin"

    /// Run without a terminal, as `ssh host command`. Exit 127: no tmux.
    /// Exit 1 and nothing printed: tmux, but no server or no sessions.
    /// `socketName` is the server's `-L` name; nil for the default server.
    public static func listSessions(socketName: String? = nil) -> String {
        "PATH=\"$PATH:\(extraPath)\"; command -v tmux >/dev/null 2>&1 || exit 127; " +
            "tmux\(socketOption(socketName)) list-sessions " +
            "-F '#{session_windows} #{session_attached} #{session_activity} #{session_name}' 2>/dev/null"
    }

    /// Every tmux server of the user on the host: each socket in tmux's
    /// directory (`$TMUX_TMPDIR`, else /tmp, then `tmux-UID`), its sessions
    /// as `listSessions` prints them after the socket's path and a tab.
    /// Exit 127: no tmux; otherwise 0, with no lines when there is nothing.
    /// A socket whose server is gone prints nothing and starts nothing.
    public static let listSessionsOnEverySocket =
        "PATH=\"$PATH:\(extraPath)\"; command -v tmux >/dev/null 2>&1 || exit 127; " +
        "d=\"${TMUX_TMPDIR:-/tmp}/tmux-$(id -u)\"; " +
        "for s in \"$d\"/*; do [ -S \"$s\" ] || continue; " +
        "tmux -S \"$s\" list-sessions " +
        "-F '#{session_windows} #{session_attached} #{session_activity} #{session_name}' 2>/dev/null | " +
        "while IFS= read -r l; do printf '%s\\t%s\\n' \"$s\" \"$l\"; done; " +
        "done; exit 0"

    /// `list-sessions`' lines, most recently used first. Lines that do not
    /// parse are left out. The name comes last, as the rest of the line: it
    /// may hold spaces, and tmux's formats write no tab - so a tab ends the
    /// socket's path that `listSessionsOnEverySocket` puts first.
    public static func parseSessions(_ output: String) -> [TmuxSessionInfo] {
        output.split(whereSeparator: \.isNewline).compactMap { line -> TmuxSessionInfo? in
            var line = line
            var socketPath: String?
            if let tab = line.firstIndex(of: "\t") {
                socketPath = String(line[..<tab])
                line = line[line.index(after: tab)...]
                guard socketPath?.isEmpty == false else { return nil }
            }
            let fields = line.split(separator: " ", maxSplits: 3, omittingEmptySubsequences: false)
            guard fields.count == 4, !fields[3].isEmpty,
                  let windows = Int(fields[0]), let attached = Int(fields[1]) else { return nil }
            let activity = TimeInterval(fields[2]).map { Date(timeIntervalSince1970: $0) }
            return TmuxSessionInfo(name: String(fields[3]), windows: windows, attachedClients: attached,
                                   lastActivity: activity, socketPath: socketPath)
        }
        .sorted { ($0.lastActivity ?? .distantPast) > ($1.lastActivity ?? .distantPast) }
    }

    /// What to type into the shell for a choice; nil for none. `-d` is not
    /// passed: other clients stay attached, as tmux does by default.
    /// `socketName` is the server's `-L` name, as for the listing; a
    /// session found by `listSessionsOnEverySocket` goes by its socket's
    /// path instead.
    public static func command(for choice: TmuxChoice, socketName: String? = nil) -> String? {
        switch choice {
        case let .attach(name, controlMode, socketPath):
            // "=" matches the name exactly, not as a prefix.
            let server = socketPath.map { " -S \(quote($0))" } ?? socketOption(socketName)
            return "\(tmux(controlMode, server: server)) attach-session -t \(quote("=" + name))"
        case let .new(name, controlMode):
            guard let name, !name.isEmpty else { return "\(tmux(controlMode, socketName)) new-session" }
            return "\(tmux(controlMode, socketName)) new-session -A -s \(quote(name))"
        case .none:
            return nil
        }
    }

    private static func tmux(_ controlMode: Bool, _ socketName: String?) -> String {
        tmux(controlMode, server: socketOption(socketName))
    }

    private static func tmux(_ controlMode: Bool, server: String) -> String {
        // The PATH the listing used, for a shell whose own lacks tmux.
        "PATH=\"$PATH:\(extraPath)\" tmux" + server + (controlMode ? " -CC" : "")
    }

    /// " -L name", or nothing for the default server.
    private static func socketOption(_ socketName: String?) -> String {
        guard let socketName, !socketName.isEmpty else { return "" }
        return " -L \(quote(socketName))"
    }

    /// One shell word, whatever the name holds.
    public static func quote(_ text: String) -> String {
        "'" + text.replacingOccurrences(of: "'", with: "'\\''") + "'"
    }
}
