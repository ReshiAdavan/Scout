#pragma once
// `mfind --browse`: a full-screen, dependency-free terminal UI over the watch
// engine. Left pane lists matching files; right pane shows the selected file
// with matches highlighted. Results refresh live. See docs/changes/SC-29.md.
//
// The model and renderer are pure (state in, lines out) so they can be unit
// tested; only runBrowse() touches the terminal.
#include "configReload.h"
#include "fsWatch.h"
#include "pretty.h"
#include "watchOutput.h"
#include <chrono>
#include <csignal>
#include <map>
#include <poll.h>
#include <set>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

namespace browse {

using Clock = std::chrono::steady_clock;

struct FileGroup { std::string file; std::vector<Match> matches; bool fresh = false; };

struct State {
    std::vector<Match> all;                      // latest results
    std::vector<FileGroup> groups;               // after filter
    std::map<std::string, Clock::time_point> added;  // match key -> when it appeared
    size_t file = 0, match = 0, fileScroll = 0;
    std::string filter, input;
    bool typing = false;
    std::string status;
    size_t searched = 0;
    double elapsedMs = 0;
};

inline std::string key(const Match& m) { return matchJson(m); }

inline bool passes(const Match& m, const std::string& filter) {
    if (filter.empty()) return true;
    auto contains = [&](const std::string& value) {
        auto lower = [](std::string s) { for (auto& c : s) if (c >= 'A' && c <= 'Z') c += 32; return s; };
        return lower(value).find(lower(filter)) != std::string::npos;
    };
    return contains(pretty::label(m)) || contains(m.tag) || contains(m.keyword) || contains(m.file);
}

// Rebuilds groups from `all`, keeping the selected file and match when they still exist.
inline void regroup(State& state, Clock::time_point now = Clock::now()) {
    const std::string selectedFile = state.file < state.groups.size() ? state.groups[state.file].file : "";
    const size_t selectedOffset = state.file < state.groups.size() && state.match < state.groups[state.file].matches.size()
        ? state.groups[state.file].matches[state.match].byteOffset : 0;
    state.groups.clear();
    for (const auto& m : state.all) {
        if (!passes(m, state.filter)) continue;
        if (state.groups.empty() || state.groups.back().file != m.file) state.groups.push_back({m.file, {}, false});
        state.groups.back().matches.push_back(m);
        auto it = state.added.find(key(m));
        if (it != state.added.end() && now - it->second < std::chrono::seconds(5)) state.groups.back().fresh = true;
    }
    state.file = 0; state.match = 0;
    for (size_t i = 0; i < state.groups.size(); ++i) if (state.groups[i].file == selectedFile) {
        state.file = i;
        const auto& ms = state.groups[i].matches;
        for (size_t j = 0; j < ms.size(); ++j) if (ms[j].byteOffset <= selectedOffset) state.match = j;
    }
}

// Applies a new result set, remembering which matches are new.
inline void update(State& state, std::vector<Match> matches, bool initial, Clock::time_point now = Clock::now()) {
    std::set<std::string> before;
    for (const auto& m : state.all) before.insert(key(m));
    size_t addedCount = 0, removedCount = 0;
    std::set<std::string> after;
    for (const auto& m : matches) {
        const auto k = key(m); after.insert(k);
        if (!initial && !before.count(k)) { state.added[k] = now; ++addedCount; }
    }
    for (const auto& k : before) if (!after.count(k)) { ++removedCount; state.added.erase(k); }
    for (auto it = state.added.begin(); it != state.added.end();) it = now - it->second > std::chrono::seconds(5) ? state.added.erase(it) : std::next(it);
    state.all = std::move(matches);
    regroup(state, now);
    if (addedCount || removedCount) state.status = "+" + std::to_string(addedCount) + " added, -" + std::to_string(removedCount) + " removed";
}

// ---- Rendering -----------------------------------------------------------------

// Display width in terminal cells, approximated as UTF-8 code points, ignoring ANSI escapes.
inline size_t displayWidth(const std::string& s) {
    size_t width = 0;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\033') { while (i < s.size() && s[i] != 'm') ++i; continue; }
        if ((static_cast<unsigned char>(s[i]) & 0xc0) != 0x80) ++width;
    }
    return width;
}

inline std::string fit(const std::string& s, size_t width) {  // plain text: truncate from the left, pad right
    if (displayWidth(s) <= width) return s + std::string(width - displayWidth(s), ' ');
    if (width == 0) return "";
    std::string tail = s;
    while (displayWidth(tail) > width - 1) {
        size_t cut = 1; while (cut < tail.size() && (static_cast<unsigned char>(tail[cut]) & 0xc0) == 0x80) ++cut;
        tail.erase(0, cut);
    }
    return "…" + tail;
}

inline std::vector<std::string> fileLines(const std::string& path) {
    std::string text; std::vector<std::string> lines;
    if (!pretty::readWhole(path, text)) return lines;
    size_t start = 0;
    for (size_t i = 0; i <= text.size(); ++i) {
        if (i == text.size() || text[i] == '\n') {
            if (i == text.size() && start == i && !lines.empty()) break;
            std::string line = text.substr(start, i - start);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            lines.push_back(std::move(line)); start = i + 1;
        }
    }
    return lines;
}

// Renders the whole screen as `height` lines of at most `width` cells.
inline std::vector<std::string> render(State& state, const Options& options, const std::vector<std::string>& words,
                                       size_t width, size_t height, bool color) {
    std::vector<std::string> screen;
    const char* reset = color ? "\033[0m" : "";
    const char* inverse = color ? "\033[7m" : "";
    const char* dim = color ? "\033[2m" : "";
    const char* green = color ? "\033[32m" : "";
    size_t files = state.groups.size(), total = 0;
    for (const auto& g : state.groups) total += g.matches.size();
    std::string title = " Scout browse  " + std::to_string(total) + " matches in " + std::to_string(files) + " files  (" +
        std::to_string(state.searched) + " searched)";
    if (!state.filter.empty()) title += "  filter: " + state.filter;
    if (!state.status.empty()) title += "  " + state.status;
    screen.push_back(std::string(inverse) + fit(title, width) + reset);

    const size_t bodyHeight = height > 2 ? height - 2 : 0;
    const size_t leftWidth = std::max<size_t>(16, std::min<size_t>(width / 3, 48));
    const size_t rightWidth = width > leftWidth + 3 ? width - leftWidth - 3 : 0;
    if (state.file < state.fileScroll) state.fileScroll = state.file;
    if (bodyHeight && state.file >= state.fileScroll + bodyHeight) state.fileScroll = state.file - bodyHeight + 1;

    // Right pane: window of the selected file centred on the current match.
    std::vector<std::string> right;
    if (state.groups.empty()) right.push_back(state.all.empty() ? "No matches yet." : "No matches for this filter.");
    else {
        const auto& group = state.groups[state.file];
        const auto lines = fileLines(group.file);
        const auto& current = group.matches[std::min(state.match, group.matches.size() - 1)];
        std::map<size_t, std::vector<const Match*>> byLine;
        for (const auto& m : group.matches) byLine[m.line].push_back(&m);
        const auto colors = pretty::colorMap(state.all, options, words);
        const size_t first = current.line > bodyHeight / 2 ? current.line - bodyHeight / 2 : 1;
        const size_t numberWidth = std::to_string(std::max<size_t>(1, std::min(lines.size(), first + bodyHeight))).size();
        for (size_t line = first; line < first + bodyHeight && line <= lines.size(); ++line) {
            std::vector<pretty::Span> spans; bool fresh = false;
            auto hit = byLine.find(line);
            if (hit != byLine.end())
                for (const auto* m : hit->second) {
                    auto c = colors.find(pretty::label(*m));
                    const bool isCurrent = m->byteOffset == current.byteOffset && m->keyword == current.keyword;
                    std::string spanColor = c == colors.end() ? pretty::kPalette[0] : c->second;
                    if (isCurrent) spanColor += "\033[4m";  // underline the current match
                    spans.push_back({m->column - 1, m->column - 1 + matchLength(*m), spanColor});
                    if (state.added.count(key(*m))) fresh = true;
                }
            std::sort(spans.begin(), spans.end(), [](const pretty::Span& a, const pretty::Span& b) { return a.start < b.start; });
            const std::string number = std::to_string(line);
            const bool here = line == current.line;
            std::string prefix = std::string(here ? ">" : " ") + std::string(numberWidth - number.size(), ' ') + number + " ";
            const size_t budget = rightWidth > prefix.size() + 1 ? rightWidth - prefix.size() : 1;
            std::string body = pretty::renderLine(lines[line - 1], spans, color, budget);
            std::string row = std::string(fresh ? green : (hit != byLine.end() ? "" : dim)) + prefix + reset + body;
            right.push_back(row);
        }
    }

    for (size_t row = 0; row < bodyHeight; ++row) {
        std::string left;
        const size_t index = state.fileScroll + row;
        if (index < state.groups.size()) {
            const auto& g = state.groups[index];
            const std::string count = " " + std::to_string(g.matches.size());
            const std::string mark = g.fresh ? "+" : " ";
            const size_t nameWidth = leftWidth > count.size() + 1 ? leftWidth - count.size() - 1 : 0;
            std::string cell = mark + fit(g.file, nameWidth) + count;
            if (index == state.file) left = std::string(inverse) + cell + reset;
            else left = std::string(g.fresh ? green : "") + cell + reset;
        } else left = std::string(leftWidth, ' ');
        std::string line = left + " " + std::string(dim) + "│" + reset + " ";
        if (row < right.size()) line += right[row];
        screen.push_back(line);
    }
    std::string help = state.typing ? " filter: " + state.input + "_   Enter apply  Esc cancel"
        : " j/k file  n/N match  / filter  Enter open in $EDITOR  r rescan  q quit";
    screen.push_back(std::string(inverse) + fit(help, width) + reset);
    return screen;
}

// ---- Navigation ------------------------------------------------------------------

inline void moveFile(State& s, int delta) {
    if (s.groups.empty()) return;
    const long next = std::max(0L, std::min<long>(long(s.groups.size()) - 1, long(s.file) + delta));
    if (size_t(next) != s.file) { s.file = size_t(next); s.match = 0; }
}

inline void moveMatch(State& s, int delta) {  // crosses file boundaries
    if (s.groups.empty()) return;
    if (delta > 0) {
        if (s.match + 1 < s.groups[s.file].matches.size()) ++s.match;
        else if (s.file + 1 < s.groups.size()) { ++s.file; s.match = 0; }
    } else {
        if (s.match > 0) --s.match;
        else if (s.file > 0) { --s.file; s.match = s.groups[s.file].matches.size() - 1; }
    }
}

// Returns false when the user quits.
inline bool handleKey(State& s, const std::string& k) {
    if (s.typing) {
        if (k == "\r" || k == "\n") { s.filter = s.input; s.typing = false; regroup(s); }
        else if (k == "\033") s.typing = false;
        else if (k == "\x7f" || k == "\b") { if (!s.input.empty()) { size_t cut = s.input.size() - 1; while (cut && (static_cast<unsigned char>(s.input[cut]) & 0xc0) == 0x80) --cut; s.input.erase(cut); } }
        else if (k.size() >= 1 && static_cast<unsigned char>(k[0]) >= 32 && k[0] != '\033') s.input += k;
        return true;
    }
    if (k == "q" || k == "\x03") return false;
    if (k == "j" || k == "\033[B") moveFile(s, 1);
    else if (k == "k" || k == "\033[A") moveFile(s, -1);
    else if (k == "\033[6~") moveFile(s, 10);
    else if (k == "\033[5~") moveFile(s, -10);
    else if (k == "n" || k == "\033[C") moveMatch(s, 1);
    else if (k == "N" || k == "\033[D") moveMatch(s, -1);
    else if (k == "/") { s.typing = true; s.input = s.filter; }
    else if (k == "\033" && !s.filter.empty()) { s.filter.clear(); regroup(s); }
    return true;
}

// ---- Terminal --------------------------------------------------------------------

class Terminal {
    termios saved{};
    bool active = false;
public:
    void enter() {
        if (tcgetattr(STDIN_FILENO, &saved) != 0) throw std::runtime_error("--browse needs an interactive terminal");
        termios raw = saved;
        raw.c_lflag &= ~(ICANON | ECHO | ISIG | IEXTEN);
        raw.c_iflag &= ~(IXON | ICRNL);
        raw.c_cc[VMIN] = 0; raw.c_cc[VTIME] = 0;
        tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw);
        std::cout << "\033[?1049h\033[?25l" << std::flush;
        active = true;
    }
    void leave() {
        if (!active) return;
        std::cout << "\033[?25h\033[?1049l" << std::flush;
        tcsetattr(STDIN_FILENO, TCSAFLUSH, &saved);
        active = false;
    }
    ~Terminal() { leave(); }
};

inline void size(size_t& width, size_t& height) {
    struct winsize ws{};
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col && ws.ws_row) { width = ws.ws_col; height = ws.ws_row; }
    else { width = 100; height = 30; }
}

inline std::string readKey(int timeoutMs) {
    pollfd fd{STDIN_FILENO, POLLIN, 0};
    if (poll(&fd, 1, timeoutMs) <= 0) return "";
    char buffer[16]; ssize_t n = read(STDIN_FILENO, buffer, 1);
    if (n <= 0) return "";
    std::string k(buffer, 1);
    if (k == "\033") {  // escape sequence, or a lone Esc if nothing follows quickly
        pollfd more{STDIN_FILENO, POLLIN, 0};
        if (poll(&more, 1, 30) > 0) { n = read(STDIN_FILENO, buffer, sizeof buffer); if (n > 0) k.append(buffer, size_t(n)); }
    } else if ((static_cast<unsigned char>(k[0]) & 0xc0) == 0xc0) {  // rest of a UTF-8 character
        const size_t need = (static_cast<unsigned char>(k[0]) >= 0xf0) ? 3 : (static_cast<unsigned char>(k[0]) >= 0xe0) ? 2 : 1;
        n = read(STDIN_FILENO, buffer, need); if (n > 0) k.append(buffer, size_t(n));
    }
    return k;
}

// Opens the current match in $VISUAL/$EDITOR (default vi). `code`/`cursor` get -g file:line:col.
inline void openEditor(const Match& m, Terminal& terminal) {
    const char* editor = std::getenv("VISUAL"); if (!editor || !*editor) editor = std::getenv("EDITOR");
    std::string command = editor && *editor ? editor : "vi";
    const std::string base = command.substr(0, command.find(' '));
    const bool vscode = base.size() >= 4 && (base.substr(base.size() - 4) == "code" || base.find("cursor") != std::string::npos);
    const std::string location = vscode ? m.file + ":" + std::to_string(m.line) + ":" + std::to_string(m.column) : m.file;
    const std::string lineArg = vscode ? "-g" : "+" + std::to_string(m.line);
    terminal.leave();
    // Like system(): the editor owns Ctrl-C while it runs; it must not quit the browser.
    struct sigaction ignore{}, oldInt{}, oldQuit{};
    ignore.sa_handler = SIG_IGN; sigemptyset(&ignore.sa_mask);
    sigaction(SIGINT, &ignore, &oldInt); sigaction(SIGQUIT, &ignore, &oldQuit);
    const pid_t pid = fork();
    if (pid == 0) {
        std::signal(SIGINT, SIG_DFL); std::signal(SIGQUIT, SIG_DFL);
        const std::string script = command + " \"$@\"";
        execl("/bin/sh", "sh", "-c", script.c_str(), "sh", lineArg.c_str(), location.c_str(), static_cast<char*>(nullptr));
        _exit(127);
    }
    if (pid > 0) { int status = 0; while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {} }
    sigaction(SIGINT, &oldInt, nullptr); sigaction(SIGQUIT, &oldQuit, nullptr);
    terminal.enter();
}

inline volatile std::sig_atomic_t* stopFlag = nullptr;

inline int runBrowse(int argc, char** argv, Config active) {
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) throw std::runtime_error("--browse needs an interactive terminal");
    SearchSession session;
    State state;
    std::string configError;
    Terminal terminal; terminal.enter();
    const bool color = active.options.color != "never";
    auto lastScan = Clock::now() - std::chrono::hours(1);
    bool initial = true, forceScan = true;
    fswatch::Gate gate;
    while (!stopFlag || *stopFlag) {
        const auto now = Clock::now();
        if (forceScan || now - lastScan >= std::chrono::milliseconds(active.options.pollMs)) {
            const auto& o = active.options;
            if (forceScan) gate.requestScan();
            if (gate.shouldScan(o.watchBackend, {o.root, {o.keywords, o.config}, {o.cache}}) || initial) {
                const auto started = Clock::now();
                try {
                    auto matches = reloadAndRun(argc, argv, session, active, configError, initial,
                                                [&](const std::string& message) { state.status = message; });
                    state.searched = session.scannedFiles + session.cacheHits;
                    if (!session.oversizedFiles.empty())
                        state.status = "skipped " + std::to_string(session.oversizedFiles.size()) + " file(s) over --max-file-mb";
                    state.elapsedMs = std::chrono::duration<double, std::milli>(Clock::now() - started).count();
                    update(state, std::move(matches), initial);
                    initial = false;
                } catch (const RetryScan&) { state.status = "files changed during scan; retrying"; gate.requestScan(); }
                catch (const std::exception& error) {
                    if (initial) throw;  // startup stays strict
                    state.status = std::string("error: ") + error.what();  // e.g. root removed; keep last results
                    gate.requestScan();
                }
            }
            lastScan = Clock::now(); forceScan = false;
        }
        size_t width = 0, height = 0; size(width, height);
        const auto screen = render(state, active.options, active.words, width, height, color);
        std::string frame = "\033[H";
        for (size_t i = 0; i < screen.size(); ++i) { frame += screen[i]; frame += "\033[K"; if (i + 1 < screen.size()) frame += "\r\n"; }
        std::cout << frame << std::flush;
        const auto k = readKey(100);
        if (k.empty()) continue;
        if (!state.typing && (k == "\r" || k == "\n") && !state.groups.empty()) {
            const auto& group = state.groups[state.file];
            openEditor(group.matches[std::min(state.match, group.matches.size() - 1)], terminal);
            std::cout << "\033[2J" << std::flush;
            continue;
        }
        if (!state.typing && k == "r") { forceScan = true; continue; }
        if (!handleKey(state, k)) break;
    }
    terminal.leave();
    return 0;
}

}  // namespace browse
