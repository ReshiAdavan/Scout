#include "core/searchSession.h"
#include "helpers/cli.h"
#include "helpers/output.h"
#include "helpers/matchView.h"
#include "helpers/statistics.h"
#include "helpers/watchOutput.h"
#include <csignal>
#include <chrono>
#include <thread>
#include <unistd.h>
#include "helpers/configReload.h"
#include "helpers/pretty.h"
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
                "  --ignore-case            fold ASCII A-Z\n"
                "  --whole-word             require ASCII word boundaries\n"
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
                "Watching and caching\n"
                "  --watch [--poll-ms N]    re-search on changes and print added/removed matches\n"
                "  --cache FILE             reuse results across runs (Scout snapshot files only)\n"
                "  --index-mb N             retained-result budget (default 64)\n"
                "  --threads N              scanning threads (default 4)\n"
                "\n"
                "Examples\n"
                "  mfind src --keywords todo.txt -C 2\n"
                "  mfind . --ignore-case --whole-word --extension cpp --count\n"
                "  mfind --config scout.conf --profile migration --format json\n"
                "  mfind src --watch --format jsonl\n"
                "\n"
                "Exit codes: 0 matches, 1 no matches, 2 error; watch exits 0 on interrupt.\n";
            return 0;
        }
        if (options.version) { std::cout << "Scout 0.3\n"; return 0; }
        std::signal(SIGINT, signalHandler); std::signal(SIGTERM, signalHandler);
        SearchSession session;
        std::vector<Match> previous;
        // Strict on the first load: a bad configuration at startup is an error in every mode.
        Config active = loadConfig(argc, argv, false);
        options = active.options;
        std::string configError;
        bool firstRound = true;
        while (running) {
            const auto started = std::chrono::steady_clock::now();
            if (!firstRound) {
                // Watch reloads are transactional: a candidate replaces the active configuration only
                // when it is complete, valid and unchanged across a short settle read.
                try {
                    Config candidate = loadConfig(argc, argv, true);
                    if (configKey(candidate) != configKey(active)) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(50));
                        Config confirm = loadConfig(argc, argv, true);
                        if (configKey(confirm) == configKey(candidate)) active = std::move(confirm);
                    }
                    if (!configError.empty()) { std::cerr << "mfind: configuration recovered\n"; configError.clear(); }
                } catch (const std::exception& error) {
                    if (configError != error.what()) {
                        std::cerr << "mfind: keeping last valid configuration: " << error.what() << '\n';
                        configError = error.what();
                    }
                }
            }
            firstRound = false;
            options = active.options;
            const auto& words = active.words;
            std::vector<Match> matches;
            try { matches = selectMatches(session.scan(options, words), options.matchMode, words); }
            catch (const RetryScan& error) {
                if (!options.watch) throw;
                std::cerr << "mfind: retrying changed filesystem snapshot: " << error.what() << '\n';
                for (size_t waited = 0; running && waited < options.pollMs; waited += 50)
                    std::this_thread::sleep_for(std::chrono::milliseconds(std::min<size_t>(50, options.pollMs - waited)));
                continue;
            }
            if (!options.rules.empty()) {
                std::vector<Match> labeled;
                for (const auto& match : matches) for (const auto& rule : options.rules) if (rule.pattern == match.keyword) {
                    auto copy = match; copy.id = rule.id; copy.tag = rule.tag; labeled.push_back(std::move(copy));
                }
                matches = std::move(labeled);
            }
            matches = queryFiles(matches, options, words);
            if (options.watch) { printChanges(previous, matches, options); previous = matches; }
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
            for (size_t waited = 0; running && waited < options.pollMs; waited += 50)
                std::this_thread::sleep_for(std::chrono::milliseconds(std::min<size_t>(50, options.pollMs - waited)));
        }
        return 0;
    } catch (const std::exception& error) { std::cerr << "mfind: " << error.what() << '\n'; return 2; }
}
