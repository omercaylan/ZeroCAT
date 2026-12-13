#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include <poll.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

namespace {
constexpr std::array commands{
    "uptime", "ethercat master", "ethercat slaves", "ethercat slaves -v",
    "ethercat version", "ip -br link", "uname -a", "free -h", "systemctl --failed",
};

winsize terminalSize() {
    winsize size{};
    ioctl(STDOUT_FILENO, TIOCGWINSZ, &size);
    if (size.ws_col == 0) size.ws_col = 40;
    if (size.ws_row == 0) size.ws_row = 11;
    return size;
}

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

enum class Key { Up, Down, Enter, Escape, Quit, Other };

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
        case 'k':
        case 'K': return Key::Up;
        case 'j':
        case 'J': return Key::Down;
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
            return Key::Other;
        }
        default: return Key::Other;
    }
}

struct Output {
    std::vector<std::string> lines;
    int code;
    std::chrono::milliseconds elapsed{};
    const char* notice = nullptr;
};

Output execute(std::size_t selected, pid_t& pending) {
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
        // Only fixed menu entries reach this shell.
        execl("/bin/sh", "sh", "-c", commands[selected], static_cast<char*>(nullptr));
        _exit(127);
    }
    close(pipeEnds[1]);
    if (child == -1) {
        close(pipeEnds[0]);
        return {{"Could not start command"}, 1};
    }
    setpgid(child, child);

    std::string content;
    std::array<char, 1024> buffer{};
    bool truncated = false;
    pollfd watched[]{{STDIN_FILENO, POLLIN, 0}, {pipeEnds[0], POLLIN, 0}};
    int status = 0;
    const char* notice = nullptr;
    for (;;) {
        if (watched[1].fd == -1) {
            const auto result = waitpid(child, &status, WNOHANG);
            if (result == child) break;
            if (result == -1 && errno != EINTR) {
                return {{"Could not collect command status"}, 1};
            }
        }
        const auto remaining = started + std::chrono::seconds(5) - Clock::now();
        if (remaining <= Clock::duration::zero()) {
            notice = "Command timed out";
            break;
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
                const auto keep = std::min(static_cast<std::size_t>(count), limit - content.size());
                content.append(buffer.data(), keep);
                truncated |= keep < static_cast<std::size_t>(count);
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
        return {{}, 1, {}, notice};
    }
    Output output{{}, WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status)};
    output.elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started);
    for (auto& byte : content) {
        const auto value = static_cast<unsigned char>(byte);
        if ((value < ' ' && value != '\n') || value == 127) byte = ' ';
    }
    std::istringstream input(content);
    for (std::string line; std::getline(input, line);) output.lines.push_back(line);
    if (output.lines.empty()) output.lines.emplace_back("(no output)");
    if (truncated) output.lines.emplace_back("(output truncated)");
    return output;
}

void view(const Output& output, const char* command) {
    std::size_t offset = 0;
    for (;;) {
        const auto size = terminalSize();
        const auto columns = size.ws_col;
        const auto rows = std::max(1, size.ws_row - 3);
        std::vector<std::string> wrapped;
        for (const auto& line : output.lines) {
            if (line.empty()) wrapped.emplace_back();
            for (std::size_t start = 0; start < line.size(); start += columns) {
                wrapped.push_back(line.substr(start, columns));
            }
        }
        const auto maxOffset = wrapped.size() > static_cast<std::size_t>(rows)
                                   ? wrapped.size() - rows : 0;
        offset = std::min(offset, maxOffset);
        std::cout << "\033[H\033[2J\033[36m" << command << "\033[0m\n";
        for (auto index = offset; index < std::min(offset + rows, wrapped.size()); ++index) {
            std::cout << wrapped[index] << '\n';
        }
        std::cout << (output.code ? "\033[31m" : "\033[32m")
                  << "Exit " << output.code << "\033[0m  " << output.elapsed.count()
                  << " ms\nK/J Scroll  Esc/Q Back" << std::flush;
        switch (readKey()) {
            case Key::Escape:
            case Key::Quit: return;
            case Key::Up: if (offset > 0) --offset; break;
            case Key::Down: if (offset < maxOffset) ++offset; break;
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
    const char* notice = nullptr;
    for (;;) {
        const auto visible = static_cast<std::size_t>(std::max(1, terminalSize().ws_row - 2));
        first = std::min(first, selected);
        if (selected - first >= visible) first = selected - visible + 1;
        first = std::min(first, commands.size() - std::min(visible, commands.size()));
        std::cout << "\033[H\033[2J\033[36m" << (notice ? notice : "Command Runner")
                  << "\033[0m\n";
        for (auto index = first; index < std::min(first + visible, commands.size()); ++index) {
            if (selected == index) std::cout << "\033[7m> ";
            else std::cout << "  ";
            std::cout << commands[index] << "\033[0m\n";
        }
        std::cout << "K/J Move  Enter Run  Q Quit" << std::flush;
        auto key = readKey(pending > 0 ? 50 : -1);
        while (pending > 0) {
            const auto result = waitpid(pending, nullptr, WNOHANG);
            if (result == pending || (result == -1 && errno == ECHILD)) pending = -1;
            if (key != Key::Other) break;
            key = readKey(pending > 0 ? 50 : -1);
        }
        notice = nullptr;
        switch (key) {
            case Key::Up: if (selected > 0) --selected; break;
            case Key::Down: if (selected + 1 < commands.size()) ++selected; break;
            case Key::Enter: {
                if (pending > 0) {
                    notice = "Waiting for previous command";
                    break;
                }
                std::cout << "\033[H\033[2JRunning " << commands[selected]
                          << "\nEsc Cancel" << std::flush;
                const auto output = execute(selected, pending);
                notice = output.notice;
                if (!notice) view(output, commands[selected]);
                break;
            }
            case Key::Quit: return 0;
            default: break;
        }
    }
}
