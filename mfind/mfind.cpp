#include "core/searchSession.h"
#include "helpers/cli.h"
#include "helpers/output.h"
#include "helpers/matchView.h"
#include "helpers/statistics.h"
#include "helpers/watchOutput.h"
#include "helpers/fsWatch.h"

#ifndef SCOUT_VERSION
#define SCOUT_VERSION "dev"  // set by the Makefile from the git tag
#endif
#include <csignal>
#include <cstdlib>
#include <cstdio>
#include <chrono>
#include <thread>
#include <unistd.h>
#include "helpers/configReload.h"
#include "helpers/pretty.h"
#include "helpers/browse.h"
#include "helpers/stream.h"
volatile std::sig_atomic_t running = 1;
void signalHandler(int) { running = 0; }
int main(int argc, char** argv) {
    try {
        auto options = parseOptions(argc, argv);
        if (options.help) {
            std::cout <<
                "Scout: fast multi-keyword literal search\n"
                "\n"
                "Usage: mfind [ROOT] [options]\n"
                "\n"
                "Keywords\n"
                "  --keywords FILE          one literal per line (default keywords.txt)\n"
                "  --config FILE --profile NAME   use a named search profile\n"
                "\n"
                "Matching\n"
                "  --ignore-case            fold case (ASCII A-Z, or Unicode with --tokenizer unicode)\n"
                "  --whole-word             require word boundaries (per tokenizer)\n"
                "  --match-mode MODE        all | longest-per-start | leftmost-longest\n"
                "  --extension EXT          only search EXT files (repeatable)\n"
                "  --require-all ID | --require-any ID   keep files containing all/any IDs (repeatable)\n"
                "\n"
                "Output\n"
                "  --format FORMAT          pretty | text | editor | json | jsonl | csv | lsp\n"
                "                           (default: pretty on a terminal, text otherwise)\n"
                "  -C, --context N          N lines around each match (pretty); -A N after, -B N before\n"
                "  -c, --count              matches per file\n"
                "  -l, --files-with-matches only print matching file paths\n"
                "  --color auto|always|never\n"
                "  --stats                  JSON statistics on stderr\n"
                "\n"
                "Tokenizers\n"
                "  --tokenizer NAME         bytes (default) | unicode | ident\n"
                "                           unicode: Unicode case folding and word boundaries\n"
                "                           ident: getUserName also finds get_user_name, GET-USER-NAME\n"
                "  --subword                with ident: match whole camelCase/snake/kebab parts\n"
                "\n"
                "Interactive\n"
                "  --browse                 full-screen browser with live updates (j/k, n/N, /, Enter, q)\n"
                "\n"
                "Watching and caching\n"
                "  --watch [--poll-ms N]    re-search on changes and print added/removed matches\n"
                "  --watch-backend B        auto (default) | events | poll; events skip idle rounds\n"
                "  --verify-content         hash every file each round instead of trusting stat\n"
                "  --cache FILE             reuse results across runs (Scout snapshot files only)\n"
                "  --index-mb N             retained-result budget (default 64)\n"
                "  --max-file-mb N          skip and report files larger than N MB (default 256)\n"
                "  --slice-kb N             split files larger than N KB across threads (default 8192)\n"
                "  --threads N              scanning threads (default 4)\n"
                "\n"
                "Examples\n"
                "  mfind src --keywords todo.txt -C 2\n"
                "  mfind . --ignore-case --whole-word --extension cpp --count\n"
                "  mfind --config scout.conf --profile migration --format json\n"
                "  mfind src --watch --format jsonl\n"
                "  mfind src --tokenizer ident --keywords old-apis.txt --browse\n"
                "\n"
                "Exit codes: 0 matches, 1 no matches, 2 error; watch exits 0 on interrupt.\n";
            return 0;
        }
        if (options.version) { std::cout << "Scout " << SCOUT_VERSION << '\n'; return 0; }
        // A one-shot run keeps the default action, so Ctrl-C stops it with the signal's status.
        if (options.watch || options.browse) { std::signal(SIGINT, signalHandler); std::signal(SIGTERM, signalHandler); }
        if (options.browse) { browse::stopFlag = &running; return browse::runBrowse(argc, argv, loadConfig(argc, argv, false)); }
        SearchSession session;
        std::vector<Match> previous;
        // Strict on the first load: a bad configuration at startup is an error in every mode.
        Config active = loadConfig(argc, argv, false);
        options = active.options;
        session.detail = SearchSession::Detail::forOptions(options);
        // One-shot searches stream records as files finish instead of collecting them.
        // LSP output is a single array of locations, and pretty output groups by file with
        // a footer, so both keep the collected path.
        if (!options.watch && options.cache.empty() && options.format != "lsp" &&
            (options.format != "pretty" || options.countOnly || options.filesOnly)) {
            const auto started = std::chrono::steady_clock::now();
            queryFiles({}, options, active.words);  // reject unknown --require-* IDs before printing anything
            StreamPrinter printer(options, active.words);
            session.stream = &printer;
            // On an error the files before it are already printed: close the document so the
            // output stays well-formed, and exit 2 so the caller knows it is incomplete.
            try { session.scan(options, active.words); }
            catch (...) { printer.finish(); throw; }
            const size_t records = printer.finish();
            if (!session.oversizedFiles.empty()) {
                std::cerr << "mfind: skipped " << session.oversizedFiles.size() << " file(s) larger than --max-file-mb "
                          << options.maxFileBytes / (1024 * 1024) << ':';
                for (const auto& file : session.oversizedFiles) std::cerr << ' ' << file;
                std::cerr << '\n';
            }
            if (options.stats) printStatisticsTotals(printer.statistics(), session,
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count());
            // Skips tearing down the matcher and buffers; leak checkers do not cover this path.
            std::cout.flush(); std::fflush(stdout); std::cerr.flush();
            std::_Exit(records ? 0 : 1);
        }
        std::string configError;
        bool firstRound = true;
        fswatch::Gate gate;
        std::vector<std::string> reportedOversized;
        const auto pause = [&] { gate.pause(options.pollMs, running); };
        while (running) {
            // Between rounds, filesystem events decide whether anything needs to be read at all.
            // The watcher starts before the first round so nothing written during it is missed.
            if (options.watch && !gate.shouldScan(options.watchBackend, {options.root, {options.keywords, options.config}, {options.cache}}) && !firstRound) {
                pause();
                continue;
            }
            const auto started = std::chrono::steady_clock::now();
            std::vector<Match> matches;
            // Events that named only files limit the round to those files.
            std::vector<std::string> changed;
            const bool onlyChanged = options.watch && !firstRound && gate.changedPaths(options.root, changed);
            session.limitNextScanTo(onlyChanged ? std::optional(std::move(changed)) : std::nullopt);
            try {
                matches = reloadAndRun(argc, argv, session, active, configError, firstRound,
                                       [](const std::string& message) { std::cerr << "mfind: " << message << '\n'; });
                firstRound = false;
            }
            catch (const RetryScan& error) {
                if (!options.watch) throw;
                std::cerr << "mfind: retrying changed filesystem snapshot: " << error.what() << '\n';
                gate.requestScan();
                pause();
                continue;
            }
            options = active.options;
            const auto& words = active.words;
            // Skipped files are always reported (once per change in watch mode), never dropped silently.
            if (session.oversizedFiles != reportedOversized) {
                reportedOversized = session.oversizedFiles;
                if (!reportedOversized.empty()) {
                    std::cerr << "mfind: skipped " << reportedOversized.size() << " file(s) larger than --max-file-mb "
                              << options.maxFileBytes / (1024 * 1024) << ':';
                    for (const auto& file : reportedOversized) std::cerr << ' ' << file;
                    std::cerr << '\n';
                }
            }
            if (options.watch) printChanges(previous, matches, options);
            else if (options.countOnly || options.filesOnly) pretty::printSummaryLines(matches, options);
            else if (options.format == "pretty") {
                pretty::printPretty(matches, options, words);
                pretty::printFooter(matches, options, words, session.scannedFiles + session.cacheHits,
                    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count());
            }
            else printResults(matches, options);
            if (options.stats) printStatistics(matches, options, words, session,
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count());
            if (!options.watch) return matches.empty() ? 1 : 0;
            previous = std::move(matches);
            pause();
        }
        return 0;
    } catch (const std::exception& error) { std::cerr << "mfind: " << error.what() << '\n'; return 2; }
}
