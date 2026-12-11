#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include <poll.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

namespace {
constexpr std::array commands{"uptime", "ethercat master"};
constexpr std::array invocations{
    "timeout -k 1s 5s uptime 2>&1",
    "timeout -k 1s 5s ethercat master 2>&1",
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

Key readKey() {
    switch (readByte(-1)) {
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
};

Output execute(std::size_t selected) {
    constexpr std::size_t limit = 16 * 1024;
    auto* pipe = popen(invocations[selected], "r");
    if (!pipe) return {{"Could not start command"}, 1};

    std::string content;
    std::array<char, 1024> buffer{};
    bool truncated = false;
    while (const auto count = fread(buffer.data(), 1, buffer.size(), pipe)) {
        const auto keep = std::min(count, limit - content.size());
        content.append(buffer.data(), keep);
        truncated |= keep < count;
    }
    const auto status = pclose(pipe);
    Output output{{}, status >= 0 && WIFEXITED(status) ? WEXITSTATUS(status) : 1};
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
        winsize size{};
        ioctl(STDOUT_FILENO, TIOCGWINSZ, &size);
        const auto columns = size.ws_col > 0 ? size.ws_col : 40;
        const auto rows = size.ws_row > 3 ? size.ws_row - 3 : 8;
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
                  << "Exit " << output.code << "\033[0m  Esc/Q Back" << std::flush;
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
    for (;;) {
        std::cout << "\033[H\033[2J\033[36mCommand Runner\033[0m\n\n";
        for (std::size_t index = 0; index < commands.size(); ++index) {
            if (selected == index) std::cout << "\033[7m> ";
            else std::cout << "  ";
            std::cout << commands[index] << "\033[0m\n";
        }
        std::cout << "\nEnter Run  Q Quit" << std::flush;
        switch (readKey()) {
            case Key::Up: if (selected > 0) --selected; break;
            case Key::Down: if (selected + 1 < commands.size()) ++selected; break;
            case Key::Enter:
                std::cout << "\033[H\033[2JRunning " << commands[selected] << std::flush;
                view(execute(selected), commands[selected]);
                break;
            case Key::Quit: return 0;
            default: break;
        }
    }
}
