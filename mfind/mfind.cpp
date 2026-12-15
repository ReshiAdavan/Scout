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
volatile std::sig_atomic_t running = 1;
void signalHandler(int) { running = 0; }
int main(int argc, char** argv) {
    try {
        auto options = parseOptions(argc, argv);
        if (options.help) {
            std::cout << "Usage: mfind [root] [--keywords FILE] [--watch] [--threads N]\n"
                         "  --cache FILE --index-mb N\n"
                         "  --stats --require-all ID (repeat) | --require-any ID (repeat)\n"
                         "  --config FILE --profile NAME\n"
                         "  --match-mode all|longest-per-start|leftmost-longest\n"
                         "  --ignore-case --whole-word\n"
                         "  --extension EXT (repeatable) --poll-ms N --color auto|always|never\n"
                         "--format text|editor|json|jsonl|csv|lsp\n"
                         "Exit codes: 0 matches, 1 no matches, 2 error; watch exits 0 on interrupt.\n";
            return 0;
        }
        if (options.version) { std::cout << "Scout 0.2\n"; return 0; }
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
