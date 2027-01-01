#include <algorithm>
#include <array>
#include <cerrno>
#include <cctype>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>
#include <nlohmann/json.hpp>

#include <poll.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

namespace {
constexpr std::array defaults{
    "uptime", "ethercat master", "ethercat slaves", "ethercat slaves -v",
    "ethercat version", "ip -br link", "uname -a", "free -h", "systemctl --failed",
};

struct Command {
    std::string text;
    int timeoutMs = 5000;
    std::string category = "General";
};
constexpr int maxTimeoutMs = 3600000;
constexpr std::size_t maxCategoryLength = 24;

std::filesystem::path configFile() {
    namespace fs = std::filesystem;
    if (const auto* config = std::getenv("XDG_CONFIG_HOME"); config && fs::path(config).is_absolute())
        return fs::path(config) / "cardputer-command-runner/commands.json";
    if (const auto* home = std::getenv("HOME"); home && fs::path(home).is_absolute())
        return fs::path(home) / ".config/cardputer-command-runner/commands.json";
    throw std::runtime_error("No configuration directory");
}

std::vector<Command> loadCommands() {
    const auto path = configFile();
    if (!std::filesystem::exists(path)) return {};
    std::ifstream input(path);
    auto entries = nlohmann::json::parse(input).at("commands");
    if (!entries.is_array()) throw std::runtime_error("Expected a commands array");
    if (entries.empty()) throw std::runtime_error("Empty command list");
    std::vector<Command> commands;
    for (const auto& entry : entries) {
        auto text = entry.at("command").get<std::string>();
        auto category = entry.value("category", std::string("General"));
        const auto& timeout = entry.at("timeout_ms");
        if (text.empty() || text.size() > 1024 ||
            std::any_of(text.begin(), text.end(), [](unsigned char ch) { return ch < 32 || ch == 127; }) ||
            !timeout.is_number_integer() || timeout < 1 || timeout > maxTimeoutMs ||
            category.empty() || category.size() > maxCategoryLength ||
            std::any_of(category.begin(), category.end(), [](unsigned char ch) { return ch < 32 || ch >= 127; }))
            throw std::runtime_error("Invalid command or timeout");
        commands.push_back({std::move(text), timeout.get<int>(), std::move(category)});
    }
    return commands;
}

void saveCommands(const std::vector<Command>& commands) {
    auto entries = nlohmann::json::array();
    for (const auto& command : commands)
        entries.push_back({{"command", command.text}, {"timeout_ms", command.timeoutMs},
                           {"category", command.category}});
    const auto contents = nlohmann::json{{"commands", entries}}.dump(2) + "\n";
    const auto path = configFile();
    std::filesystem::create_directories(path.parent_path());
    auto temporary = path.string() + ".XXXXXX";
    const auto fd = mkstemp(temporary.data());
    if (fd == -1) throw std::runtime_error("Could not create temporary file");
    const auto written = write(fd, contents.data(), contents.size());
    const auto closed = close(fd);
    if (written != static_cast<ssize_t>(contents.size()) || closed == -1 ||
        rename(temporary.c_str(), path.c_str()) == -1) {
        unlink(temporary.c_str());
        throw std::runtime_error("Could not save commands");
    }
}

winsize terminalSize() {
    winsize size{};
    ioctl(STDOUT_FILENO, TIOCGWINSZ, &size);
    if (size.ws_col == 0) size.ws_col = 40;
    if (size.ws_row == 0) size.ws_row = 11;
    return size;
}

enum class EthernetLink { Up, Down, Unknown };

EthernetLink ethernetLink(const std::filesystem::path& carrier = "/sys/class/net/eth0/carrier") {
    std::ifstream input(carrier);
    int value;
    if (input >> value) {
        if (value == 1) return EthernetLink::Up;
        if (value == 0) return EthernetLink::Down;
    }
    return EthernetLink::Unknown;
}

std::string localClock() {
    const auto now = std::time(nullptr);
    std::tm local{};
    char timeText[6]{};
    if (!localtime_r(&now, &local) ||
        !std::strftime(timeText, sizeof(timeText), "%H:%M", &local)) {
        return "--:--";
    }
    return timeText;
}

std::string batteryLevel(const std::filesystem::path& capacity =
                             "/sys/class/power_supply/bq27220-0/capacity") {
    std::ifstream input(capacity);
    int percent;
    if (input >> percent && percent >= 0 && percent <= 100) {
        return std::to_string(percent) + "%";
    }
    return "--%";
}

std::string masterStatus(std::string_view report) {
    std::istringstream input{std::string(report)};
    std::string phase = "?";
    std::string slaves = "?";
    for (std::string line; std::getline(input, line);) {
        std::istringstream fields(line);
        std::string label, value;
        if (!(fields >> label >> value)) continue;
        if (label == "Phase:") {
            if (value == "Idle") phase = "IDLE";
            if (value == "Operation") phase = "OP";
            if (value == "Orphaned") phase = "ORPHAN";
        } else if (label == "Slaves:") {
            unsigned int count = 0;
            const auto end = value.data() + value.size();
            const auto parsed = std::from_chars(value.data(), end, count);
            if (parsed.ec == std::errc{} && parsed.ptr == end) slaves = std::to_string(count);
        }
    }
    return "EC " + phase + " S:" + slaves;
}

class MasterMonitor {
public:
    ~MasterMonitor() {
        if (reader_ >= 0) close(reader_);
        if (child_ > 0) {
            kill(-child_, SIGKILL);
            waitpid(child_, nullptr, WNOHANG);
        }
    }

    void refresh() {
        const auto now = std::chrono::steady_clock::now();
        if (child_ > 0 || now < nextCheck_) return;
        nextCheck_ = now + std::chrono::seconds(3);
        int ends[2];
        if (pipe2(ends, O_CLOEXEC) == -1) {
            label = "EC ERR";
            return;
        }
        if (fcntl(ends[0], F_SETFL, O_NONBLOCK) == -1) {
            close(ends[0]);
            close(ends[1]);
            label = "EC ERR";
            return;
        }
        report_.clear();
        child_ = fork();
        if (child_ == 0) {
            const auto null = open("/dev/null", O_RDWR);
            if (setpgid(0, 0) == -1 || null == -1 || dup2(null, STDIN_FILENO) == -1 ||
                dup2(null, STDERR_FILENO) == -1 || dup2(ends[1], STDOUT_FILENO) == -1) _exit(126);
            close(null);
            execlp("timeout", "timeout", "-k", "1s", "2s", "ethercat", "master", "-m", "0",
                   static_cast<char*>(nullptr));
            _exit(127);
        }
        close(ends[1]);
        if (child_ == -1) {
            close(ends[0]);
            label = "EC ERR";
            return;
        }
        reader_ = ends[0];
    }

    bool collect() {
        if (child_ <= 0) return false;
        std::array<char, 4096> buffer{};
        const auto count = read(reader_, buffer.data(), buffer.size());
        if (count > 0) {
            report_.append(buffer.data(), std::min(static_cast<std::size_t>(count),
                                                   buffer.size() - report_.size()));
            return false;
        }
        if (count == -1 && (errno == EAGAIN || errno == EINTR)) return false;
        int status = 0;
        const auto result = waitpid(child_, &status, WNOHANG);
        if (result == 0 || (result == -1 && errno == EINTR)) return false;
        std::string next = "EC ERR";
        if (result == child_ && WIFEXITED(status)) {
            if (WEXITSTATUS(status) == 127) next = "EC N/A";
            if (WEXITSTATUS(status) == 0 && count == 0) next = masterStatus(report_);
        }
        close(reader_);
        reader_ = -1;
        child_ = -1;
        const auto changed = label != next;
        label = std::move(next);
        return changed;
    }

    std::string label = "EC ?";
    bool running() const { return child_ > 0; }

private:
    pid_t child_ = -1;
    int reader_ = -1;
    std::string report_;
    std::chrono::steady_clock::time_point nextCheck_{};
};

class Terminal {
public:
    Terminal() {
        if (tcgetattr(STDIN_FILENO, &original_) == -1) return;
        auto mode = original_;
        mode.c_lflag &= ~(ICANON | ECHO | ISIG);
        mode.c_cc[VMIN] = 1;
        mode.c_cc[VTIME] = 0;
        ready = tcsetattr(STDIN_FILENO, TCSAFLUSH, &mode) == 0;
        if (ready) std::cout << "\033[?1049h\033[?25l";
    }

    ~Terminal() {
        if (!ready) return;
        tcsetattr(STDIN_FILENO, TCSAFLUSH, &original_);
        std::cout << "\033[0m\033[?25h\033[?1049l" << std::flush;
    }

    bool ready = false;

private:
    termios original_{};
};

enum class Key {
    Up, Down, Left, Right, Enter, Escape, Add, Edit, Copy, Delete, MoveUp, MoveDown,
    Timeout, Save, Logs, Search, Next, Previous, Category, Help, Rerun, First, Last, FailedOnly, LastRun, Quit, Other
};

int readByte(int delay) {
    pollfd input{STDIN_FILENO, POLLIN, 0};
    int result;
    do {
        result = poll(&input, 1, delay);
    } while (result == -1 && errno == EINTR);
    if (result == 0) return -1;
    unsigned char byte;
    return result > 0 && read(STDIN_FILENO, &byte, 1) == 1 ? byte : -2;
}

Key readKey(int delay = -1) {
    switch (readByte(delay)) {
        case '1': return Key::First;
        case '0': return Key::Last;
        case 'j':
        case 'J': return Key::LastRun;
        case 'o':
        case 'O': return Key::FailedOnly;
        case 'a':
        case 'A': return Key::Add;
        case 'e':
        case 'E': return Key::Edit;
        case 'c':
        case 'C': return Key::Copy;
        case 'z':
        case 'Z': return Key::Left;
        case 'u':
        case 'U': return Key::MoveUp;
        case 'i':
        case 'I': return Key::MoveDown;
        case 'd':
        case 'D': return Key::Delete;
        case 't':
        case 'T': return Key::Timeout;
        case 's':
        case 'S': return Key::Save;
        case 'r':
        case 'R': return Key::Rerun;
        case 'l':
        case 'L': return Key::Logs;
        case 'b':
        case 'B': return Key::Search;
        case 'n':
        case 'N': return Key::Next;
        case 'p':
        case 'P': return Key::Previous;
        case 'g':
        case 'G': return Key::Category;
        case 'h':
        case 'H': return Key::Help;
        case 'f':
        case 'F': return Key::Up;
        case 'x':
        case 'X': return Key::Down;
        case -2:
        case 3:
        case 'q':
        case 'Q': return Key::Quit;
        case '\r':
        case '\n': return Key::Enter;
        case 27: {
            const auto prefix = readByte(50);
            if (prefix == -1) return Key::Escape;
            if (prefix != '[' && prefix != 'O') return Key::Other;
            const auto direction = readByte(50);
            if (direction == 'A') return Key::Up;
            if (direction == 'B') return Key::Down;
            if (direction == 'C') return Key::Right;
            if (direction == 'D') return Key::Left;
            return Key::Other;
        }
        default: return Key::Other;
    }
}

std::string editField(const char* title, std::string text, const char* action = "Save") {
    for (;;) {
        const auto width = static_cast<std::size_t>(std::max(1, terminalSize().ws_col - 2));
        const auto offset = text.size() >= width ? text.size() - width + 1 : 0;
        std::cout << "\033[H\033[2J" << title << "\n> " << text.substr(offset)
                  << "\nEnter " << action << "  Esc Back\nCtrl+U Clear" << std::flush;
        const auto byte = readByte(-1);
        if (byte == '\r' || byte == '\n') {
            const auto first = text.find_first_not_of(' ');
            return first == std::string::npos ? std::string{} : text.substr(first);
        }
        if (byte == 27 || byte == 3 || byte < 0) return {};
        if (byte == 21) {
            text.clear();
        } else if (byte == 127 || byte == 8) {
            if (!text.empty()) text.pop_back();
        } else if (byte >= 32 && byte < 127 && text.size() < 1024) {
            text.push_back(static_cast<char>(byte));
        }
    }
}

bool containsIgnoringCase(std::string_view field, std::string_view query) {
    return query.empty() || std::search(field.begin(), field.end(), query.begin(), query.end(),
                                        [](unsigned char a, unsigned char b) {
                                            return std::tolower(a) == std::tolower(b);
                                        }) != field.end();
}

const char* searchCommands(const std::vector<Command>& commands, std::size_t& selected) {
    const auto query = editField("Search commands", {}, "Find");
    if (query.empty()) return nullptr;

    std::vector<std::size_t> matches;
    for (std::size_t index = 0; index < commands.size(); ++index) {
        if (containsIgnoringCase(commands[index].text, query) ||
            containsIgnoringCase(commands[index].category, query)) {
            matches.push_back(index);
        }
    }
    if (matches.empty()) return "No matching commands";

    std::size_t result = 0;
    std::size_t column = 0;
    std::size_t first = 0;
    for (;;) {
        const auto size = terminalSize();
        const auto visible = static_cast<std::size_t>(std::max(1, size.ws_row - 3));
        const auto columns = static_cast<std::size_t>(size.ws_col);
        first = std::min(first, result);
        if (result - first >= visible) first = result - visible + 1;
        const auto& match = commands[matches[result]];
        const auto textWidth = static_cast<std::size_t>(std::max(1, size.ws_col - 2));
        const auto maxColumn = match.text.size() > textWidth ? match.text.size() - textWidth : 0;
        column = std::min(column, maxColumn);
        const auto position = std::to_string(result + 1) + "/" + std::to_string(matches.size());
        const auto details = position + " " + std::to_string(match.timeoutMs) + "ms | " + match.category;
        const auto header = details.size() + 8 <= columns ? "Matches " + details : details;
        std::cout << "\033[H\033[2J\033[1;30;46m" << header.substr(0, columns)
                  << "\033[0m\n";
        for (auto index = first; index < first + visible; ++index) {
            if (index < matches.size()) {
                std::string row = result == index ? "> " : "  ";
                row += commands[matches[index]].text.substr(index == result ? column : 0, textWidth);
                row.resize(columns, ' ');
                if (result == index) std::cout << "\033[1;30;46m";
                std::cout << row << "\033[0m";
            }
            std::cout << '\n';
        }
        std::cout << "\033[7mF/X Select 1/0 Ends Z/C Scroll\033[0m\n\033[7mEnter Choose Esc Back\033[0m" << std::flush;
        const auto previous = result;
        switch (readKey()) {
            case Key::Up: if (result > 0) --result; break;
            case Key::Down: if (result + 1 < matches.size()) ++result; break;
            case Key::Left: column -= std::min(column, std::size_t{8}); break;
            case Key::Copy:
            case Key::Right: column = std::min(column + 8, maxColumn); break;
            case Key::First: result = 0; break;
            case Key::Last: result = matches.size() - 1; break;
            case Key::Enter:
                selected = matches[result];
                return nullptr;
            case Key::Escape:
            case Key::Quit: return nullptr;
            default: break;
        }
        if (previous != result) column = 0;
    }
}

struct Output {
    std::vector<std::string> lines;
    int code;
    std::chrono::milliseconds elapsed{};
    const char* notice = nullptr;
    std::time_t startedAt = -1;
    std::time_t finishedAt = -1;
};

Output execute(const Command& command, pid_t& pending) {
    using Clock = std::chrono::steady_clock;
    constexpr std::size_t limit = 16 * 1024;
    int pipeEnds[2];
    if (pipe2(pipeEnds, O_CLOEXEC) == -1) return {{"Could not open output pipe"}, 1};
    if (fcntl(pipeEnds[0], F_SETFL, O_NONBLOCK) == -1) {
        close(pipeEnds[0]);
        close(pipeEnds[1]);
        return {{"Could not configure output pipe"}, 1};
    }

    const auto started = Clock::now();
    const auto startedAt = std::time(nullptr);
    const auto child = fork();
    if (child == 0) {
        close(pipeEnds[0]);
        const auto input = open("/dev/null", O_RDONLY);
        if (setpgid(0, 0) == -1 || input == -1 || dup2(input, STDIN_FILENO) == -1 ||
            dup2(pipeEnds[1], STDOUT_FILENO) == -1 ||
            dup2(pipeEnds[1], STDERR_FILENO) == -1) {
            _exit(126);
        }
        close(input);
        close(pipeEnds[1]);
        execl("/bin/sh", "sh", "-c", command.text.c_str(), static_cast<char*>(nullptr));
        _exit(127);
    }
    close(pipeEnds[1]);
    if (child == -1) {
        close(pipeEnds[0]);
        return {{"Could not start command"}, 1};
    }
    setpgid(child, child);

    std::string content;
    std::string preview;
    std::array<char, 1024> buffer{};
    bool truncated = false;
    pollfd watched[]{{STDIN_FILENO, POLLIN, 0}, {pipeEnds[0], POLLIN, 0}};
    int status = 0;
    const char* notice = nullptr;
    const auto size = terminalSize();
    const auto columns = size.ws_col;
    const auto previewRows = static_cast<std::size_t>(std::max(0, size.ws_row - 4));
    const auto title = "Running " + command.text;
    std::cout << "\033[H\033[2J\033[36m" << title.substr(0, columns)
              << "\033[0m\033[" << previewRows + 4 << ";1HEsc Cancel" << std::flush;
    auto refreshAt = started;
    for (;;) {
        if (watched[1].fd == -1) {
            const auto result = waitpid(child, &status, WNOHANG);
            if (result == child) break;
            if (result == -1 && errno != EINTR) {
                return {{"Could not collect command status"}, 1};
            }
        }
        const auto now = Clock::now();
        const auto remaining = started + std::chrono::milliseconds(command.timeoutMs) - now;
        if (remaining <= Clock::duration::zero()) {
            notice = "Command timed out";
            break;
        }
        if (now >= refreshAt) {
            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - started).count();
            const auto left = std::chrono::ceil<std::chrono::milliseconds>(remaining).count();
            const auto elapsedText = "Elapsed " + std::to_string(elapsed) + " ms";
            const auto remainingText = "Timeout in " + std::to_string(left) + " ms";
            std::cout << "\033[2;1H\033[K" << elapsedText.substr(0, columns)
                      << "\033[3;1H\033[K" << remainingText.substr(0, columns);
            std::istringstream recent(preview);
            std::vector<std::string> lines;
            for (std::string line; std::getline(recent, line);) lines.push_back(std::move(line));
            const auto first = lines.size() > previewRows ? lines.size() - previewRows : 0;
            for (std::size_t row = 0; row < previewRows; ++row) {
                std::cout << "\033[" << row + 4 << ";1H\033[K";
                if (first + row < lines.size()) std::cout << lines[first + row].substr(0, columns);
            }
            std::cout << std::flush;
            refreshAt = now + std::chrono::milliseconds(250);
        }
        const auto wait = std::clamp(std::chrono::ceil<std::chrono::milliseconds>(remaining).count(),
                                     std::chrono::milliseconds::rep{1},
                                     std::chrono::milliseconds::rep{50});
        if (poll(watched, 2, static_cast<int>(wait)) == -1) {
            if (errno == EINTR) continue;
            notice = "Command monitor failed";
            break;
        }
        if (watched[0].revents) {
            const auto key = readKey();
            if (key == Key::Escape || key == Key::Quit) {
                notice = "Command cancelled";
                break;
            }
        }
        if (watched[1].revents) {
            const auto count = read(pipeEnds[0], buffer.data(), buffer.size());
            if (count > 0) {
                for (ssize_t index = 0; index < count; ++index) {
                    const auto byte = static_cast<unsigned char>(buffer[index]);
                    if ((byte < ' ' && byte != '\n') || byte == 127) buffer[index] = ' ';
                }
                const auto keep = std::min(static_cast<std::size_t>(count), limit - content.size());
                content.append(buffer.data(), keep);
                truncated |= keep < static_cast<std::size_t>(count);
                preview.append(buffer.data(), count);
                constexpr std::size_t previewLimit = 4096;
                if (preview.size() > previewLimit) preview.erase(0, preview.size() - previewLimit);
            } else if (count == 0 || (errno != EAGAIN && errno != EINTR)) {
                close(pipeEnds[0]);
                watched[1].fd = -1;
            }
        }
    }
    if (notice) {
        kill(-child, SIGKILL);
        if (watched[1].fd != -1) close(pipeEnds[0]);
        pending = child;
    }
    Output output{{}, 1};
    output.notice = notice;
    if (!notice) output.code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    output.startedAt = startedAt;
    output.finishedAt = std::time(nullptr);
    output.elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started);
    std::istringstream input(content);
    for (std::string line; std::getline(input, line);) output.lines.push_back(line);
    if (output.lines.empty()) output.lines.emplace_back("(no output)");
    if (truncated) output.lines.emplace_back("(output truncated)");
    return output;
}

std::filesystem::path logDirectory() {
    namespace fs = std::filesystem;
    fs::path data;
    if (const auto* xdg = std::getenv("XDG_DATA_HOME"); xdg && fs::path(xdg).is_absolute()) {
        data = xdg;
    } else if (const auto* home = std::getenv("HOME"); home && fs::path(home).is_absolute()) {
        data = fs::path(home) / ".local/share";
    } else {
        throw std::runtime_error("No data directory");
    }

    return data / "cardputer-command-runner/logs";
}

std::string utcTimestamp(std::time_t time, const char* format) {
    std::tm utc{};
    char timestamp[32]{};
    if (time == -1 || !gmtime_r(&time, &utc) ||
        !std::strftime(timestamp, sizeof(timestamp), format, &utc)) return {};
    return timestamp;
}

void saveLog(const Output& output, const char* command) {
    namespace fs = std::filesystem;
    const auto timestamp = utcTimestamp(std::time(nullptr), "%Y%m%dT%H%M%SZ");
    if (timestamp.empty()) throw std::runtime_error("Could not format log timestamp");
    const auto startedAt = utcTimestamp(output.startedAt, "%Y-%m-%d %H:%M:%S");
    const auto finishedAt = utcTimestamp(output.finishedAt, "%Y-%m-%d %H:%M:%S");
    std::ostringstream log;
    log << "Command: " << command
        << "\nStarted (UTC): " << (startedAt.empty() ? "unavailable" : startedAt)
        << "\nFinished (UTC): " << (finishedAt.empty() ? "unavailable" : finishedAt)
        << "\nSaved (UTC): " << timestamp
        << "\nStatus: " << (output.notice ? output.notice : output.code == 0 ? "success" : "failed")
        << "\nExit code: " << (output.notice ? "unavailable" : std::to_string(output.code))
        << "\nDuration: " << output.elapsed.count()
        << " ms\n\nOutput (stdout and stderr):\n";
    for (const auto& line : output.lines) log << line << '\n';
    const auto contents = log.str();

    const auto directory = logDirectory();
    fs::create_directories(directory);
    auto filename = (directory / (timestamp + "-XXXXXX.log")).string();
    const auto fd = mkstemps(filename.data(), 4);
    if (fd == -1) throw std::runtime_error("Could not create log");
    const auto written = write(fd, contents.data(), contents.size());
    const auto closed = close(fd);
    if (written != static_cast<ssize_t>(contents.size()) || closed == -1) {
        unlink(filename.c_str());
        throw std::runtime_error("Could not write log");
    }
}

Key view(const Output& output, const char* title, bool savedLog = false) {
    std::size_t offset = 0;
    std::size_t column = 0;
    std::string query;
    std::size_t matchRow = 0;
    std::size_t matchColumn = 0;
    std::size_t longestLine = 0;
    for (const auto& line : output.lines) longestLine = std::max(longestLine, line.size());
    const char* notice = nullptr;
    for (;;) {
        const auto size = terminalSize();
        const auto columns = size.ws_col;
        const auto rows = std::max(1, size.ws_row - 3);
        const auto maxOffset = output.lines.size() > static_cast<std::size_t>(rows)
                                   ? output.lines.size() - rows : 0;
        const auto maxColumn = longestLine > columns ? longestLine - columns : 0;
        offset = std::min(offset, maxOffset);
        column = std::min(column, maxColumn);
        const auto titleText = std::string_view(title).substr(0, columns);
        std::cout << "\033[H\033[2J\033[1;30;46m" << titleText
                  << std::string(columns - titleText.size(), ' ') << "\033[0m\n";

        const auto end = std::min(offset + rows, output.lines.size());
        std::ostringstream status;
        if (!savedLog) {
            status << (output.code == 0 ? "OK " : "ERR ") << "Exit " << output.code
                   << " " << output.elapsed.count() << "ms ";
        }
        status << (end == 0 ? 0 : offset + 1) << '-' << end << '/' << output.lines.size();
        if (maxColumn > 0) status << " C" << column + 1;
        std::cout << (savedLog || output.code == 0 ? "\033[36m" : "\033[31m")
                  << status.str().substr(0, columns) << "\033[0m\n";

        for (auto index = offset; index < offset + rows; ++index) {
            if (index < end && column < output.lines[index].size()) {
                const auto line = std::string_view(output.lines[index]).substr(column, columns);
                if (!query.empty() && index == matchRow && matchColumn >= column &&
                    matchColumn - column < line.size()) {
                    const auto start = matchColumn - column;
                    const auto length = std::min(query.size(), line.size() - start);
                    std::cout << line.substr(0, start) << "\033[7m" << line.substr(start, length)
                              << "\033[0m" << line.substr(start + length);
                } else {
                    std::cout << line;
                }
            }
            std::cout << '\n';
        }
        const auto footer = notice ? notice : savedLog ? "U/I Page B Find P/N Esc Back"
                                                       : "U/I Page B Find P/N R Run S Save";
        std::cout << "\033[36m" << std::string_view(footer).substr(0, columns)
                  << "\033[0m" << std::flush;
        const auto key = readKey();
        notice = nullptr;
        switch (key) {
            case Key::Escape:
            case Key::Quit: return key;
            case Key::Search:
            case Key::Next:
            case Key::Previous: {
                const bool repeat = key != Key::Search && !query.empty();
                const bool backward = key == Key::Previous && repeat;
                auto text = repeat ? query : editField("Find in output", {}, "Find");
                if (text.empty()) break;
                const auto first = repeat ? matchRow : 0;
                bool found = false;
                const auto count = output.lines.size();
                for (std::size_t step = 0; step < count + (repeat ? 1 : 0); ++step) {
                    const auto row = (first + (backward ? count - step : step)) % count;
                    const auto& line = output.lines[row];
                    const bool current = repeat && step == 0;
                    if (backward && current && matchColumn == 0) continue;
                    const auto position = backward
                        ? line.rfind(text, current ? matchColumn - 1 : std::string::npos)
                        : line.find(text, current ? matchColumn + 1 : 0);
                    if (position == std::string::npos) continue;
                    matchRow = row;
                    matchColumn = position;
                    found = true;
                    break;
                }
                if (!found) {
                    notice = "No match";
                    break;
                }
                query = std::move(text);
                offset = std::min(matchRow, maxOffset);
                column = std::min(matchColumn, maxColumn);
                break;
            }
            case Key::Rerun:
                if (!savedLog) return key;
                break;
            case Key::Save:
                if (savedLog) break;
                try {
                    saveLog(output, title);
                    notice = "Log saved";
                } catch (const std::exception&) {
                    notice = "Could not save log";
                }
                break;
            case Key::Up: if (offset > 0) --offset; break;
            case Key::Down: if (offset < maxOffset) ++offset; break;
            case Key::MoveUp: offset -= std::min(offset, static_cast<std::size_t>(rows)); break;
            case Key::MoveDown: offset = std::min(offset + rows, maxOffset); break;
            case Key::First: offset = 0; break;
            case Key::Last: offset = maxOffset; break;
            case Key::Left: column -= std::min(column, std::size_t{8}); break;
            case Key::Copy:
            case Key::Right: column = std::min(column + 8, maxColumn); break;
            default: break;
        }
    }
}

Output readLog(const std::filesystem::path& path) {
    constexpr std::size_t limit = 32 * 1024;
    std::ifstream input(path, std::ios::binary);
    std::string contents(limit, '\0');
    input.read(contents.data(), contents.size());
    if (!input.is_open() || input.bad() || (input.fail() && !input.eof())) {
        throw std::runtime_error("Could not read log");
    }
    contents.resize(input.gcount());
    const bool truncated = input.peek() != std::char_traits<char>::eof();
    for (auto& ch : contents) {
        const auto byte = static_cast<unsigned char>(ch);
        if ((byte < 32 && byte != '\n') || byte == 127) ch = ' ';
    }
    Output output{{}, 0};
    std::istringstream lines(contents);
    for (std::string line; std::getline(lines, line);) output.lines.push_back(line);
    if (output.lines.empty()) output.lines.emplace_back("(empty log)");
    if (truncated) output.lines.emplace_back("(log truncated)");
    return output;
}

bool confirmDelete(const char* prompt, std::string_view name, std::size_t width) {
    std::cout << "\033[H\033[2J" << prompt << '\n' << name.substr(0, width)
              << "\nEnter Delete  Esc Back" << std::flush;
    for (;;) {
        const auto key = readKey();
        if (key == Key::Enter) return true;
        if (key == Key::Escape || key == Key::Quit) return false;
    }
}

bool logMatches(const std::filesystem::path& path, const std::string& query, bool failedOnly) {
    const bool filenameMatches = containsIgnoringCase(path.filename().string(), query);
    if (!failedOnly && filenameMatches) return true;
    try {
        const auto output = readLog(path);
        if (failedOnly) {
            const auto headerEnd = std::find(output.lines.begin(), output.lines.end(), "");
            const auto status = std::find_if(output.lines.begin(), headerEnd, [](const auto& line) {
                return line.compare(0, 8, "Status: ") == 0;
            });
            if (status == headerEnd || *status != "Status: failed") return false;
        }
        if (filenameMatches) return true;
        for (const auto& line : output.lines) {
            if (containsIgnoringCase(line, query)) return true;
        }
    } catch (const std::runtime_error&) {
        // A log may disappear or become unreadable during a search.
    }
    return false;
}

auto listLogs(const std::string& query, bool failedOnly = false) {
    namespace fs = std::filesystem;
    const auto directory = logDirectory();
    std::vector<std::pair<fs::file_time_type, fs::path>> logs;
    if (!fs::exists(directory)) return logs;
    for (const auto& entry : fs::directory_iterator(directory)) {
        if (entry.path().extension() == ".log" && fs::is_regular_file(entry.symlink_status())) {
            const auto filename = entry.path().filename().string();
            if (std::any_of(filename.begin(), filename.end(),
                            [](unsigned char ch) { return ch < 32 || ch >= 127; })) continue;
            std::error_code error;
            const auto time = entry.last_write_time(error);
            if (!error && logMatches(entry.path(), query, failedOnly)) logs.emplace_back(time, entry.path());
        }
    }
    std::sort(logs.rbegin(), logs.rend());
    return logs;
}

std::string logCommand(const std::filesystem::path& path) {
    std::ifstream input(path);
    constexpr std::string_view prefix = "Command: ";
    std::array<char, prefix.size() + 1024 + 2> header{};
    if (!input.getline(header.data(), header.size())) return {};
    std::string_view line(header.data());
    if (line.substr(0, prefix.size()) != prefix) return {};
    line.remove_prefix(prefix.size());
    if (std::any_of(line.begin(), line.end(), [](unsigned char ch) {
            return ch < 32 || ch == 127;
        })) return {};
    return std::string(line);
}

const char* browseLogs() {
    std::string query;
    bool failedOnly = false;
    auto logs = listLogs(query);
    if (logs.empty()) return "No saved logs";
    std::size_t selected = 0;
    std::size_t first = 0;
    const char* notice = nullptr;
    for (;;) {
        const auto size = terminalSize();
        const auto visible = static_cast<std::size_t>(std::max(1, size.ws_row - 3));
        first = std::min(first, selected);
        if (selected - first >= visible) first = selected - visible + 1;
        auto header = query.empty() ? std::string("Saved logs") : "Find: " + query;
        if (failedOnly) header = "Failed | " + header;
        if (notice) {
            header = notice;
        } else {
            const auto command = logCommand(logs[selected].second);
            if (!command.empty()) header += " | " + command;
            header = std::to_string(selected + 1) + "/" + std::to_string(logs.size()) + " " + header;
        }
        std::cout << "\033[H\033[2J" << header.substr(0, size.ws_col) << '\n';
        for (auto index = first; index < std::min(first + visible, logs.size()); ++index) {
            const auto filename = logs[index].second.filename().string();
            std::cout << (index == selected ? "\033[7m> " : "  ")
                      << filename.substr(0, std::max(1, size.ws_col - 2)) << "\033[0m\n";
        }
        std::cout << "F/X U/I Page 1/0 Ends Enter Open\nD Del B Find "
                  << (failedOnly ? "O All " : "O Failed ")
                  << (query.empty() && !failedOnly ? "Esc Back" : "Esc Clear") << std::flush;
        const auto key = readKey();
        notice = nullptr;
        switch (key) {
            case Key::Escape:
                if (query.empty() && !failedOnly) return nullptr;
                failedOnly = false;
                query.clear();
                logs = listLogs(query);
                if (logs.empty()) return "No saved logs";
                selected = first = 0;
                break;
            case Key::FailedOnly:
            case Key::Search: {
                const bool searching = key == Key::Search;
                auto text = searching ? editField("Search logs", {}, "Find") : query;
                if (searching && text.empty()) break;
                const bool nextFailedOnly = searching ? failedOnly : !failedOnly;
                auto matches = listLogs(text, nextFailedOnly);
                if (matches.empty()) {
                    notice = nextFailedOnly ? "No matching failed logs" : "No matching logs";
                    break;
                }
                logs.swap(matches);
                failedOnly = nextFailedOnly;
                query = std::move(text);
                selected = first = 0;
                break;
            }
            case Key::Quit: return nullptr;
            case Key::Up: if (selected > 0) --selected; break;
            case Key::Down: if (selected + 1 < logs.size()) ++selected; break;
            case Key::First: selected = 0; break;
            case Key::Last: selected = logs.size() - 1; break;
            case Key::MoveUp: selected -= std::min(selected, visible); break;
            case Key::MoveDown: selected = std::min(selected + visible, logs.size() - 1); break;
            case Key::Delete: {
                const auto& path = logs[selected].second;
                if (!confirmDelete("Delete log?", path.filename().string(), size.ws_col)) break;
                const auto removed = unlink(path.c_str()) == 0;
                if (!removed && errno != ENOENT) {
                    notice = "Could not delete log";
                    break;
                }
                logs.erase(logs.begin() + selected);
                notice = removed ? "Log deleted" : "Log already missing";
                if (logs.empty()) {
                    if (query.empty() && !failedOnly) return notice;
                    failedOnly = false;
                    query.clear();
                    logs = listLogs(query);
                    if (logs.empty()) return notice;
                }
                selected = std::min(selected, logs.size() - 1);
                break;
            }
            case Key::Enter:
                try {
                    const auto& path = logs[selected].second;
                    view(readLog(path), path.filename().c_str(), true);
                } catch (const std::exception&) {
                    notice = "Could not read log";
                }
                break;
            default: break;
        }
    }
}
}

int main() {
    Terminal terminal;
    if (!terminal.ready || !isatty(STDOUT_FILENO)) {
        std::cerr << "Run this application in a terminal.\n";
        return 1;
    }
    std::size_t selected = 0;
    std::size_t first = 0;
    pid_t pending = -1;
    std::optional<std::size_t> lastRun;
    Output interrupted{{}, 1};
    std::string interruptedCommand;
    const char* notice = nullptr;
    std::vector<Command> commands;
    bool configReadable = true;
    try {
        commands = loadCommands();
    } catch (const std::exception&) {
        configReadable = false;
        notice = "Cannot read commands.json";
    }
    if (commands.empty())
        for (const auto* command : defaults) commands.push_back({command});
    auto link = ethernetLink();
    auto clock = localClock();
    auto battery = batteryLevel();
    MasterMonitor master;
    auto refreshAt = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    for (;;) {
        master.refresh();
        const auto size = terminalSize();
        const auto columns = static_cast<std::size_t>(size.ws_col);
        const auto visible = static_cast<std::size_t>(std::max(1, size.ws_row - 3));
        first = std::min(first, selected);
        if (selected - first >= visible) first = selected - visible + 1;
        first = std::min(first, commands.size() - std::min(visible, commands.size()));
        const auto count = std::to_string(selected + 1) + "/" + std::to_string(commands.size());
        std::string header = "ZeroCAT ";
        switch (link) {
            case EthernetLink::Up: header += "ETH UP"; break;
            case EthernetLink::Down: header += "ETH DOWN"; break;
            case EthernetLink::Unknown: header += "ETH ?"; break;
        }
        if (header.size() + clock.size() + count.size() + 2 <= columns) {
            header += " " + clock;
        }
        if (header.size() + battery.size() + count.size() + 2 <= columns) {
            header += " " + battery;
        }
        if (header.size() + count.size() < columns) {
            header.append(columns - header.size() - count.size(), ' ');
            header += count;
        }
        header.resize(columns, ' ');
        std::cout << "\033[H\033[2J\033[1;30;46m" << header << "\033[0m\n";
        auto status = notice ? std::string(notice)
                             : master.label + " | " + std::to_string(commands[selected].timeoutMs) + " ms | " +
                               commands[selected].category;
        if (interrupted.notice && notice == interrupted.notice) status += " | S Save";
        std::cout << "\033[36m" << status.substr(0, columns) << "\033[0m\n";
        for (auto index = first; index < first + visible; ++index) {
            if (index < commands.size()) {
                std::string row = selected == index ? "> " : "  ";
                row += commands[index].text;
                row.resize(columns, ' ');
                if (selected == index) std::cout << "\033[1;30;46m";
                std::cout << row << "\033[0m";
            }
            std::cout << '\n';
        }
        std::cout << "\033[36m" << std::string_view("F/X Move Enter Run H Help Q Quit").substr(0, columns)
                  << "\033[0m" << std::flush;
        Key key = Key::Other;
        bool statusChanged = false;
        while (key == Key::Other && !statusChanged) {
            key = readKey(pending > 0 || master.running() ? 50 : 1000);
            statusChanged = master.collect();
            if (pending > 0) {
                const auto result = waitpid(pending, nullptr, WNOHANG);
                if (result == pending || (result == -1 && errno == ECHILD)) pending = -1;
            }
            const auto now = std::chrono::steady_clock::now();
            if (now >= refreshAt) {
                const auto nextLink = ethernetLink();
                const auto nextClock = localClock();
                const auto nextBattery = batteryLevel();
                statusChanged = statusChanged || nextLink != link || nextClock != clock || nextBattery != battery;
                link = nextLink;
                clock = nextClock;
                battery = nextBattery;
                refreshAt = now + std::chrono::seconds(1);
                master.refresh();
            }
        }
        if (key == Key::Other) continue;
        notice = nullptr;
        switch (key) {
            case Key::Up: if (selected > 0) --selected; break;
            case Key::Down: if (selected + 1 < commands.size()) ++selected; break;
            case Key::First: selected = 0; break;
            case Key::Last: selected = commands.size() - 1; break;
            case Key::LastRun:
                if (lastRun) selected = *lastRun;
                else notice = "No command run yet";
                break;
            case Key::Help:
                view({{"F/X    Select command", "1/0    First / last command", "J      Jump to last run",
                       "Enter  Run command", "A      Add command",
                       "E      Edit command", "C      Copy command", "D      Delete command",
                       "U/I    Reorder commands", "B      Search commands", "Find: 1/0 First / last match",
                       "G      Set category",
                       "T      Change timeout", "L      Open saved logs", "Logs: U/I Page up / down",
                       "Logs: B Search O Failed", "Q      Quit",
                       "Output: F/X Z/C scroll", "U/I    Page up / down", "1/0    First / last page",
                       "B Find / P Prev / N Next",
                       "R      Run again", "S      Save output",
                       "Menu: S Save interrupted run",
                       "Esc    Back / cancel"}, 0},
                     "Keyboard shortcuts", true);
                break;
            case Key::Search:
                notice = searchCommands(commands, selected);
                break;
            case Key::Logs:
                try {
                    notice = browseLogs();
                } catch (const std::exception&) {
                    notice = "Could not open logs";
                }
                break;
            case Key::Add:
            case Key::Edit:
            case Key::Category:
            case Key::Timeout: {
                if (!configReadable) {
                    notice = "Cannot read commands.json";
                    break;
                }
                std::string text;
                switch (key) {
                    case Key::Add: text = editField("Add command", {}); break;
                    case Key::Edit: text = editField("Edit command", commands[selected].text); break;
                    case Key::Category: text = editField("Category", commands[selected].category); break;
                    default:
                        text = editField("Timeout (ms)", std::to_string(commands[selected].timeoutMs));
                        break;
                }
                if (text.empty()) break;
                if (key == Key::Category && text.size() > maxCategoryLength) {
                    notice = "Category max 24 characters";
                    break;
                }
                int timeoutMs = 0;
                if (key == Key::Timeout) {
                    const auto end = text.data() + text.size();
                    const auto parsed = std::from_chars(text.data(), end, timeoutMs);
                    if (parsed.ec != std::errc{} || parsed.ptr != end ||
                        timeoutMs < 1 || timeoutMs > maxTimeoutMs) {
                        notice = "Use 1 to 3600000 ms";
                        break;
                    }
                }
                try {
                    auto updated = commands;
                    if (key == Key::Timeout) updated[selected].timeoutMs = timeoutMs;
                    else if (key == Key::Category) updated[selected].category = std::move(text);
                    else if (key == Key::Edit) updated[selected].text = std::move(text);
                    else updated.push_back({std::move(text)});
                    saveCommands(updated);
                    commands.swap(updated);
                    if (key == Key::Add) selected = commands.size() - 1;
                    notice = key == Key::Timeout ? "Timeout saved" :
                             key == Key::Category ? "Category saved" : "Command saved";
                } catch (const std::exception&) {
                    notice = key == Key::Timeout ? "Could not save timeout" : "Could not save command";
                }
                break;
            }
            case Key::MoveUp:
            case Key::MoveDown: {
                if (!configReadable) {
                    notice = "Cannot read commands.json";
                    break;
                }
                const bool movingUp = key == Key::MoveUp;
                if (movingUp ? selected == 0 : selected + 1 == commands.size()) break;
                const auto destination = movingUp ? selected - 1 : selected + 1;
                try {
                    auto updated = commands;
                    std::swap(updated[selected], updated[destination]);
                    saveCommands(updated);
                    commands.swap(updated);
                    if (lastRun == selected) lastRun = destination;
                    else if (lastRun == destination) lastRun = selected;
                    selected = destination;
                    notice = "Command moved";
                } catch (const std::exception&) {
                    notice = "Could not move command";
                }
                break;
            }
            case Key::Copy: {
                if (!configReadable) {
                    notice = "Cannot read commands.json";
                    break;
                }
                try {
                    auto updated = commands;
                    updated.push_back(commands[selected]);
                    saveCommands(updated);
                    commands.swap(updated);
                    selected = commands.size() - 1;
                    notice = "Command copied";
                } catch (const std::exception&) {
                    notice = "Could not copy command";
                }
                break;
            }
            case Key::Delete: {
                if (!configReadable) {
                    notice = "Cannot read commands.json";
                    break;
                }
                if (commands.size() == 1) {
                    notice = "Keep at least one command";
                    break;
                }
                if (!confirmDelete("Delete command?", commands[selected].text, size.ws_col)) break;
                try {
                    auto updated = commands;
                    updated.erase(updated.begin() + selected);
                    saveCommands(updated);
                    commands.swap(updated);
                    if (lastRun == selected) lastRun.reset();
                    else if (lastRun && *lastRun > selected) --*lastRun;
                    selected = std::min(selected, commands.size() - 1);
                    notice = "Command deleted";
                } catch (const std::exception&) {
                    notice = "Could not delete command";
                }
                break;
            }
            case Key::Save:
                if (!interrupted.notice) {
                    notice = "No interrupted command";
                    break;
                }
                try {
                    saveLog(interrupted, interruptedCommand.c_str());
                    interrupted = Output{{}, 1};
                    notice = "Partial log saved";
                } catch (const std::exception&) {
                    notice = "Could not save log";
                }
                break;
            case Key::Enter: {
                if (pending > 0) {
                    notice = "Waiting for previous command";
                    break;
                }
                const auto& command = commands[selected];
                lastRun = selected;
                interrupted = Output{{}, 1};
                do {
                    auto output = execute(command, pending);
                    if (output.notice) {
                        interruptedCommand = command.text;
                        interrupted = std::move(output);
                        notice = interrupted.notice;
                        break;
                    }
                    if (view(output, command.text.c_str()) != Key::Rerun) break;
                } while (true);
                break;
            }
            case Key::Quit: return 0;
            default: break;
        }
    }
}
