/*
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Yeatol <vim@vimer.org>
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are met:
 *
 * 1. Redistributions of source code must retain the above copyright notice, this
 *    list of conditions and the following disclaimer.
 *
 * 2. Redistributions in binary form must reproduce the above copyright notice,
 *    this list of conditions and the following disclaimer in the documentation
 *    and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
 * DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
 * SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
 * CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
 * OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#include "term.h"

#include <poll.h>
#include <unistd.h>
#include <termios.h>
#include <sys/ioctl.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <cwchar>
#include <format>
#include <string>
#include <vector>
#include <clocale>
#include <cstdlib>
#include <cstring>
#include <charconv>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <algorithm>
#include <string_view>
#include <system_error>

static volatile sig_atomic_t stopped           = 0;
static volatile sig_atomic_t suspend_requested = 0;
static constexpr std::array  signals           = {SIGINT, SIGTERM, SIGHUP, SIGQUIT, SIGWINCH, SIGTSTP};
static constexpr auto        escape_timeout    = std::chrono::milliseconds(100);

static void term_signal(int signal)
{
    if (signal == SIGTSTP)
    {
        suspend_requested = 1;
    }
    else if (signal != SIGWINCH)
    {
        stopped = 1;
    }
}

static bool term_error(std::string& error, const char* operation)
{
    error = std::format("{}: {}", operation, std::strerror(errno));
    return false;
}

static bool write_output(std::string_view output, std::string& error)
{
    while (!output.empty())
    {
        ssize_t written = write(STDOUT_FILENO, output.data(), output.size());
        if (written == -1)
        {
            if (errno == EINTR)
            {
                continue;
            }
            return term_error(error, "writing terminal output");
        }
        if (written == 0)
        {
            error = "writing terminal output: no progress";
            return false;
        }
        output.remove_prefix(static_cast<size_t>(written));
    }
    return true;
}

static bool enter_screen(term_t& terminal, std::string& error)
{
    termios mode = terminal.saved_mode;
    cfmakeraw(&mode);
    mode.c_lflag |= ISIG;
    if (tcsetattr(STDIN_FILENO, TCSANOW, &mode) == -1)
    {
        return term_error(error, "setting terminal mode");
    }
    terminal.screen_active       = true;
    terminal.synchronized_output = false;
    terminal.sync_query_pending  = true;
    // Save private modes where supported; close also supplies conventional defaults.
    return write_output("\033[?1049h\033[?25s\033[?7s\033[?1000s\033[?1006s"
                        "\033[?25l\033[?7l\033[?1000h\033[?1006h\033[0m\033[2J\033[H\033[?2026$p",
                        error);
}

static bool leave_screen(term_t& terminal, std::string& error)
{
    bool success = true;
    if (terminal.screen_active)
    {
        std::string restore;
        if (terminal.synchronized_output)
        {
            restore = "\033[?2026l";
        }
        restore += std::format(
            "\033[0m\033[?1006l\033[?1000l\033[?1006r\033[?1000r"
            "\033[{};1H\033[2K\033[?7h\033[?7r\033[?25h\033[?25r\033[?1049l",
            terminal.height);
        success                = write_output(restore, error);
        terminal.screen_active = false;
    }
    if (terminal.mode_saved && tcsetattr(STDIN_FILENO, TCSANOW, &terminal.saved_mode) == -1)
    {
        std::string mode_error;
        term_error(mode_error, "restoring terminal mode");
        if (!error.empty())
        {
            error += "; ";
        }
        error += mode_error;
        success = false;
    }
    return success;
}

bool term_open(term_t& terminal, std::string& error)
{
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO))
    {
        error = "an interactive terminal is required";
        return false;
    }
    const char* type = std::getenv("TERM");
    if (type == nullptr || *type == '\0' || std::strcmp(type, "dumb") == 0)
    {
        error = "a VT-compatible terminal is required (check TERM)";
        return false;
    }
    if (std::setlocale(LC_CTYPE, "") == nullptr)
    {
        error = "cannot initialize terminal character locale";
        return false;
    }
    if (tcgetattr(STDIN_FILENO, &terminal.saved_mode) == -1)
    {
        return term_error(error, "reading terminal mode");
    }
    terminal.mode_saved = true;
    stopped             = 0;
    suspend_requested   = 0;
    struct sigaction action{};
    action.sa_handler = term_signal;
    sigemptyset(&action.sa_mask);
    for (int signal : signals)
    {
        if (sigaction(signal, &action, &terminal.saved_signals[terminal.signal_count]) == -1)
        {
            return term_error(error, "installing terminal signal handler");
        }
        ++terminal.signal_count;
    }
    bool changed = false;
    return term_size(terminal, changed, error) && enter_screen(terminal, error);
}

bool term_close(term_t& terminal, std::string& error)
{
    bool success        = leave_screen(terminal, error);
    terminal.mode_saved = false;
    while (terminal.signal_count != 0)
    {
        --terminal.signal_count;
        if (sigaction(signals[terminal.signal_count], &terminal.saved_signals[terminal.signal_count], nullptr) == -1)
        {
            std::string signal_error;
            term_error(signal_error, "restoring terminal signal handler");
            if (!error.empty())
            {
                error += "; ";
            }
            error += signal_error;
            success = false;
        }
    }
    terminal.frame.clear();
    terminal.output.clear();
    terminal.synchronized_output = false;
    terminal.sync_query_pending  = false;
    terminal.input.clear();
    terminal.partial_since    = {};
    terminal.discard_sequence = false;
    return success;
}

bool term_size(term_t& terminal, bool& changed, std::string& error)
{
    winsize size{};
    changed = false;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &size) == -1)
    {
        return term_error(error, "reading terminal size");
    }
    if (size.ws_row != 0 && size.ws_col != 0 &&
        (terminal.height != size.ws_row || terminal.width != size.ws_col))
    {
        terminal.height = size.ws_row;
        terminal.width  = size.ws_col;
        changed = true;
    }
    return true;
}

static bool ascii_text(std::string_view text)
{
    return std::ranges::all_of(text, [](unsigned char ch) { return ch >= 32 && ch < 127; });
}

static bool display_text(std::string_view text, int width, bool reverse, std::string& result)
{
    result.clear();
    if (ascii_text(text))
    {
        result.assign(text.substr(0, static_cast<size_t>(width)));
        if (reverse)
        {
            result.resize(static_cast<size_t>(width), ' ');
        }
        return true;
    }
    mbstate_t state{};
    int       columns = 0;
    for (size_t offset = 0; offset < text.size();)
    {
        wchar_t character = 0;
        size_t  length    = std::mbrtowc(&character, text.data() + offset, text.size() - offset, &state);
        int     cells     = -1;
        if (length == static_cast<size_t>(-1) || length == static_cast<size_t>(-2))
        {
            state     = {};
            length    = 1;
            character = 0;
        }
        else
        {
            length = std::max<size_t>(1, length);
            if (character >= 32 && !(character >= 127 && character < 160))
            {
                cells = wcwidth(character);
            }
        }
        if (cells < 0)
        {
            cells = 1;
        }
        if (columns + cells > width)
        {
            break;
        }
        if (character < 32 || (character >= 127 && character < 160) || wcwidth(character) < 0)
        {
            result += '?';
        }
        else if (cells != 0 || columns != 0)
        {
            result.append(text.substr(offset, length));
        }
        columns += cells;
        offset += length;
    }
    if (reverse)
    {
        result.append(static_cast<size_t>(width - columns), ' ');
    }
    return ascii_text(result);
}

bool term_render(term_t& terminal, const std::vector<term_row_t>& rows, std::string& error)
{
    auto& frame = terminal.frame;
    frame.resize(static_cast<size_t>(terminal.height));
    terminal.output.clear();
    terminal.output.reserve(static_cast<size_t>(terminal.height) * static_cast<size_t>(terminal.width) * 2);
    mbstate_t   block_state{};
    wchar_t     block_character = 0;
    const bool  unicode_block   = std::mbrtowc(&block_character, "\u2588", 3, &block_state) == 3 &&
                                  block_character == L'\u2588' && wcwidth(block_character) == 1;
    const char* bar_character   = unicode_block ? "\u2588" : "-";
    if (terminal.synchronized_output)
    {
        terminal.output += "\033[?2026h";
    }
    terminal.output += "\033[H\033[2J";
    for (int row = 0; row < terminal.height; ++row)
    {
        auto& line      = frame[row];
        bool  ascii     = true;
        line.reverse    = false;
        line.foreground = term_color_t::normal;
        line.colors.clear();
        line.right_bar.clear();
        line.text.clear();
        if (static_cast<size_t>(row) < rows.size())
        {
            line.reverse    = rows[row].reverse;
            line.foreground = rows[row].foreground;
            line.colors     = rows[row].colors;
            line.right_bar  = rows[row].right_bar;
            if (line.right_bar.size() > static_cast<size_t>(terminal.width))
            {
                error = "right CPU bars exceed terminal width";
                return false;
            }
            ascii = display_text(rows[row].text, terminal.width - static_cast<int>(line.right_bar.size()),
                                 line.reverse || !line.right_bar.empty(), line.text);
            line.text.append(line.right_bar.size(), ' ');
            if (!line.colors.empty() && (!ascii || !std::ranges::is_sorted(line.colors, {}, &term_color_span_t::offset)))
            {
                error = "color spans require sanitized ASCII text and ordered byte offsets";
                return false;
            }
        }

        terminal.output += std::format("\033[{};1H\033[2K", row + 1);
        terminal.output += "\033[0m";
        if (line.reverse)
        {
            terminal.output += "\033[7m";
        }
        if (line.foreground != term_color_t::normal)
        {
            terminal.output += "\033[";
            terminal.output += std::to_string(static_cast<int>(line.foreground));
            terminal.output += 'm';
        }

        size_t offset = 0;
        for (const auto& span : line.colors)
        {
            if (span.offset >= line.text.size())
            {
                break;
            }
            terminal.output.append(line.text, offset, span.offset - offset);
            terminal.output += "\033[";
            terminal.output += std::to_string(static_cast<int>(span.color));
            terminal.output += 'm';
            offset = span.offset;
        }
        if (!line.right_bar.empty())
        {
            terminal.output.append(line.text, offset, line.text.size() - offset - line.right_bar.size());
            for (auto color : line.right_bar)
            {
                terminal.output += "\033[";
                terminal.output += std::to_string(static_cast<int>(color));
                terminal.output += 'm';
                terminal.output += color == term_color_t::normal ? " " : bar_character;
            }
        }
        else
        {
            terminal.output.append(line.text, offset);
        }
        if (line.reverse || line.foreground != term_color_t::normal || !line.colors.empty() || !line.right_bar.empty())
        {
            terminal.output += "\033[0m";
        }
    }
    terminal.output += "\033[0m";
    if (terminal.synchronized_output)
    {
        terminal.output += "\033[?2026l";
    }
    if (!write_output(terminal.output, error))
    {
        return false;
    }
    return true;
}

static void mouse_event(term_event_t& event, int button, int x, int y, bool released)
{
    event.x = x;
    event.y = y;
    button &= ~28;
    if (button == 64 || button == 65)
    {
        if (!released)
        {
            event.kind = button == 64 ? term_event_kind_t::wheel_up : term_event_kind_t::wheel_down;
        }
    }
    else if (button == 2 && !released)
    {
        event.kind = term_event_kind_t::mouse_right_press;
    }
    else if (button == 0 || button == 3)
    {
        event.kind = released || button == 3 ? term_event_kind_t::mouse_release : term_event_kind_t::mouse_press;
    }
}

static void sgr_mouse(std::string_view parameters, bool released, term_event_t& event)
{
    std::array<int, 3> values{};
    for (size_t i = 0; i < values.size(); ++i)
    {
        auto end    = parameters.find(';');
        auto field  = parameters.substr(0, end);
        auto parsed = std::from_chars(field.data(), field.data() + field.size(), values[i]);
        if (field.empty() || parsed.ec != std::errc{} || parsed.ptr != field.data() + field.size() || values[i] < 0)
        {
            return;
        }
        if (i + 1 < values.size())
        {
            if (end == std::string_view::npos)
            {
                return;
            }
            parameters.remove_prefix(end + 1);
        }
        else if (end != std::string_view::npos)
        {
            return;
        }
    }
    if (values[1] > 0 && values[2] > 0)
    {
        mouse_event(event, values[0], values[1] - 1, values[2] - 1, released);
    }
}

static bool decode_input(term_t& terminal, term_event_t& event)
{
    while (!terminal.input.empty())
    {
        size_t consumed = 1;
        if (terminal.discard_sequence)
        {
            if (terminal.input.front() == '\033')
            {
                terminal.discard_sequence = false;
                continue;
            }
            unsigned char character   = terminal.input.front();
            terminal.discard_sequence = character < 0x40 || character > 0x7e;
        }
        else if (terminal.input.front() != '\033')
        {
            event.kind      = term_event_kind_t::character;
            event.character = terminal.input.front();
        }
        else
        {
            if (terminal.input.size() < 2)
            {
                return false;
            }
            if (terminal.input[1] == '\033')
            {
                event.kind = term_event_kind_t::escape;
            }
            else if (terminal.input[1] == '[' && terminal.input.size() >= 3 && terminal.input[2] == 'M')
            {
                auto next_escape = terminal.input.find('\033', 3);
                if (next_escape < 6)
                {
                    terminal.input.erase(0, next_escape);
                    terminal.partial_since = {};
                    continue;
                }
                if (terminal.input.size() < 6)
                {
                    return false;
                }
                consumed   = 6;
                int button = static_cast<unsigned char>(terminal.input[3]) - 32;
                int x      = static_cast<unsigned char>(terminal.input[4]) - 33;
                int y      = static_cast<unsigned char>(terminal.input[5]) - 33;
                if (button >= 0 && x >= 0 && y >= 0)
                {
                    mouse_event(event, button, x, y, false);
                }
            }
            else if (terminal.input[1] == '[' || terminal.input[1] == 'O')
            {
                size_t end = 2;
                while (end < terminal.input.size() &&
                       terminal.input[end] != '\033' &&
                       (static_cast<unsigned char>(terminal.input[end]) < 0x40 ||
                        static_cast<unsigned char>(terminal.input[end]) > 0x7e))
                {
                    ++end;
                }
                if (end < terminal.input.size() && terminal.input[end] == '\033')
                {
                    terminal.input.erase(0, end);
                    terminal.partial_since = {};
                    continue;
                }
                if (end == terminal.input.size())
                {
                    if (end > 128)
                    {
                        terminal.input.clear();
                        terminal.discard_sequence = true;
                    }
                    return false;
                }
                consumed = end + 1;
                std::string_view parameters(terminal.input.data() + 2, end - 2);
                char             final = terminal.input[end];
                if (terminal.input[1] == '[' && final == 'y' && parameters.starts_with("?2026;") && parameters.ends_with('$'))
                {
                    if (terminal.sync_query_pending)
                    {
                        terminal.synchronized_output = parameters == "?2026;1$" || parameters == "?2026;2$";
                        terminal.sync_query_pending  = false;
                    }
                }
                else if (terminal.input[1] == '[' && parameters.starts_with('<') && (final == 'M' || final == 'm'))
                {
                    sgr_mouse(parameters.substr(1), final == 'm', event);
                }
                else if ((parameters.empty() || parameters == "1" || parameters.starts_with("1;")) &&
                         (final >= 'A' && final <= 'D'))
                {
                    switch (final)
                    {
                        case 'A':
                            event.kind = term_event_kind_t::up;
                            break;
                        case 'B':
                            event.kind = term_event_kind_t::down;
                            break;
                        case 'C':
                            event.kind = term_event_kind_t::right;
                            break;
                        case 'D':
                            event.kind = term_event_kind_t::left;
                            break;
                    }
                }
            }
            else
            {
                consumed = 2;
            }
        }
        terminal.input.erase(0, consumed);
        terminal.partial_since = {};
        if (event.kind != term_event_kind_t::none)
        {
            return true;
        }
    }
    return false;
}

bool term_read(term_t& terminal, term_event_t& event, int timeout_ms, std::string& error)
{
    event = {};
    if (suspend_requested && !stopped)
    {
        suspend_requested = 0;
        if (!leave_screen(terminal, error))
        {
            return false;
        }
        if (raise(SIGSTOP) != 0)
        {
            return term_error(error, "suspending terminal");
        }
        if (!enter_screen(terminal, error))
        {
            return false;
        }
        event.kind = term_event_kind_t::redraw;
        return true;
    }
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (!stopped)
    {
        if (decode_input(terminal, event))
        {
            return true;
        }
        auto now        = std::chrono::steady_clock::now();
        auto wait_until = deadline;
        if (!terminal.input.empty())
        {
            if (terminal.partial_since == std::chrono::steady_clock::time_point{})
            {
                terminal.partial_since = now;
            }
            wait_until = std::min(wait_until, terminal.partial_since + escape_timeout);
            if (now >= terminal.partial_since + escape_timeout)
            {
                // An incomplete escape can be left over after a terminal
                // reconnect or a split mouse report.  Discard it rather than
                // exposing escape bytes to the application loop.
                if (terminal.input.size() == 1)
                {
                    terminal.input.clear();
                    event.kind = term_event_kind_t::escape;
                }
                else
                {
                    terminal.input.clear();
                    terminal.discard_sequence = true;
                }
                terminal.partial_since = {};
                return true;
            }
        }
        int    wait = static_cast<int>(std::max<int64_t>(0, std::chrono::duration_cast<std::chrono::milliseconds>(wait_until - now).count()));
        pollfd descriptor{.fd = STDIN_FILENO, .events = POLLIN, .revents = 0};
        int    ready = poll(&descriptor, 1, wait);
        if (ready == -1)
        {
            if (errno == EINTR)
            {
                return true;
            }
            return term_error(error, "waiting for terminal input");
        }
        if (ready == 0)
        {
            return true;
        }
        if (descriptor.revents & (POLLERR | POLLNVAL))
        {
            error = "terminal input is unavailable";
            return false;
        }
        if (descriptor.revents & (POLLIN | POLLHUP))
        {
            char    buffer[256];
            ssize_t count = read(STDIN_FILENO, buffer, sizeof(buffer));
            if (count < 0)
            {
                if (errno == EINTR)
                {
                    return true;
                }
                return term_error(error, "reading terminal input");
            }
            if (count == 0)
            {
                error = "terminal input closed";
                return false;
            }
            terminal.input.append(buffer, static_cast<size_t>(count));
        }
    }
    return true;
}

bool term_stopped()
{
    return stopped != 0;
}
