#include "parse_script.hpp"

#include <algorithm>
#include <aloe/core>
#include <aloe/wire>
#include <array>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

#include <script.hpp>

namespace aloe::scenario {

    namespace {

        namespace detail {

            /// A read position over one line of a script, past its comment; columns are 1-based.
            class Cursor {
            public:
                explicit Cursor(const std::string_view text) noexcept
                    : text_{text} {
                }

                void skip_spaces() noexcept {
                    while (pos_ < text_.size() && (text_[pos_] == ' ' || text_[pos_] == '\t')) {
                        ++pos_;
                    }
                }

                /// The next character, or NUL at the end.
                [[nodiscard]] char peek() const noexcept {
                    return pos_ < text_.size() ? text_[pos_] : '\0';
                }

                [[nodiscard]] char peek_after_next() const noexcept {
                    return pos_ + 1 < text_.size() ? text_[pos_ + 1] : '\0';
                }

                [[nodiscard]] bool at_end() noexcept {
                    skip_spaces();
                    return pos_ >= text_.size();
                }

                [[nodiscard]] std::size_t column() const noexcept {
                    return pos_ + 1;
                }

                [[nodiscard]] std::string_view rest() const noexcept {
                    return text_.substr(pos_);
                }

                bool consume(const char expected) noexcept {
                    if (peek() == expected && pos_ < text_.size()) {
                        ++pos_;
                        return true;
                    }
                    return false;
                }

                bool consume_text(const std::string_view expected) noexcept {
                    if (rest().starts_with(expected)) {
                        pos_ += expected.size();
                        return true;
                    }
                    return false;
                }

                /// Letters, digits, `_`, `|` and `.`.
                [[nodiscard]] std::string_view take_word() noexcept {
                    return take_while([](const char c) {
                        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' ||
                               c == '|' || c == '.';
                    });
                }

                /// An unsigned integer, or a decimal with an optional leading `.`; empty when there is none.
                [[nodiscard]] std::string_view take_number() noexcept {
                    const std::size_t start       = pos_;
                    const std::string_view digits = take_while(is_digit);
                    std::size_t count             = digits.size();
                    if (peek() == '.') {
                        ++pos_;
                        count += take_while(is_digit).size();
                    }
                    if (count == 0) {
                        pos_ = start;
                        return {};
                    }
                    return text_.substr(start, pos_ - start);
                }

                [[nodiscard]] std::string_view take_token() noexcept {
                    return take_while([](const char c) { return c != ' ' && c != '\t'; });
                }

                void move_to(const std::size_t position) noexcept {
                    pos_ = position;
                }

                [[nodiscard]] std::size_t position() const noexcept {
                    return pos_;
                }

                [[nodiscard]] static bool is_digit(const char c) noexcept {
                    return c >= '0' && c <= '9';
                }

            private:
                template <typename Predicate>
                std::string_view take_while(const Predicate keep) noexcept {
                    const std::size_t start = pos_;
                    while (pos_ < text_.size() && keep(text_[pos_])) {
                        ++pos_;
                    }
                    return text_.substr(start, pos_ - start);
                }

                std::string_view text_;
                std::size_t pos_ = 0;
            };

            using Failure = std::unexpected<ParseError>;

            [[nodiscard]] Failure fail(const std::size_t column, std::string message) {
                return Failure{
                    ParseError{.line = 0, .column = column, .message = std::move(message)}
                };
            }

            template <typename T>
            [[nodiscard]] std::expected<T, ParseError> take_unsigned(Cursor& cursor, const std::string_view what) {
                cursor.skip_spaces();
                const std::size_t column = cursor.column();
                if (!Cursor::is_digit(cursor.peek())) {
                    return fail(column, std::string{"expected "} + std::string{what});
                }
                std::string_view digits = cursor.rest();
                std::size_t length      = 0;
                while (length < digits.size() && Cursor::is_digit(digits[length])) {
                    ++length;
                }
                digits = digits.substr(0, length);
                T value{};
                const auto [end, error] = std::from_chars(digits.data(), digits.data() + digits.size(), value);
                if (error != std::errc{}) {
                    return fail(column, std::string{what} + " is out of range");
                }
                cursor.move_to(cursor.position() + length);
                return value;
            }

            [[nodiscard]] std::expected<core::Duration, ParseError> parse_seconds(Cursor& cursor) {
                const std::size_t column     = cursor.column();
                const std::string_view token = cursor.take_number();
                if (token.empty()) {
                    return fail(column, "expected a time");
                }
                std::string text;
                if (token.starts_with('.')) {
                    text = "0";
                }
                text                    += token;
                double seconds           = 0;
                const auto [end, error]  = std::from_chars(text.data(), text.data() + text.size(), seconds);
                if (error != std::errc{}) {
                    return fail(column, "time is out of range");
                }
                const auto micros =
                    std::chrono::round<std::chrono::microseconds>(std::chrono::duration<double>{seconds});
                return std::chrono::duration_cast<core::Duration>(micros);
            }

            [[nodiscard]] std::expected<TimeSpec, ParseError> parse_time(Cursor& cursor) {
                if (cursor.consume('*')) {
                    return TimeSpec{.kind = TimeSpec::Kind::Any, .low = {}, .high = {}};
                }
                const bool relative = cursor.consume('+');
                const auto low      = parse_seconds(cursor);
                if (!low) {
                    return std::unexpected{low.error()};
                }
                auto high = *low;
                if (cursor.consume('~')) {
                    if (relative) {
                        cursor.consume('+');
                    }
                    const auto end = parse_seconds(cursor);
                    if (!end) {
                        return std::unexpected{end.error()};
                    }
                    high = *end;
                }
                return TimeSpec{
                    .kind = relative ? TimeSpec::Kind::Relative : TimeSpec::Kind::Absolute, .low = *low, .high = high};
            }

            [[nodiscard]] std::expected<wire::TcpFlags, ParseError> parse_flags(Cursor& cursor) {
                const std::size_t column = cursor.column();
                if (cursor.peek() == '[' || cursor.peek() == '(') {
                    return fail(column, "'" + std::string{cursor.take_token()} + "' is not supported");
                }
                if (cursor.consume('-')) {
                    return wire::TcpFlags{};
                }
                const std::string_view word = cursor.take_word();
                if (word.empty()) {
                    return fail(column, "expected packet flags");
                }
                if (word == "udp" || word == "gre" || word == "mpls") {
                    return fail(column, "'" + std::string{word} + "' is not supported");
                }
                std::uint8_t raw = 0;
                for (std::size_t index = 0; index < word.size(); ++index) {
                    switch (word[index]) {
                        case 'F':
                            raw |= std::to_underlying(wire::TcpFlag::Fin);
                            break;
                        case 'S':
                            raw |= std::to_underlying(wire::TcpFlag::Syn);
                            break;
                        case 'R':
                            raw |= std::to_underlying(wire::TcpFlag::Rst);
                            break;
                        case 'P':
                            raw |= std::to_underlying(wire::TcpFlag::Psh);
                            break;
                        case 'U':
                            raw |= std::to_underlying(wire::TcpFlag::Urg);
                            break;
                        case '.':
                            raw |= std::to_underlying(wire::TcpFlag::Ack);
                            break;
                        default:
                            return fail(column + index, std::string{"unknown flag '"} + word[index] + "'");
                    }
                }
                return wire::TcpFlags::from_raw(raw);
            }

            /// `first:last(length)`, for a TCP segment or the TCP segment an ICMP error quotes.
            template <typename Line>
            [[nodiscard]] std::expected<void, ParseError> parse_range(Cursor& cursor, Line& packet) {
                cursor.skip_spaces();
                const std::size_t column = cursor.column();
                const auto first         = take_unsigned<std::uint32_t>(cursor, "a sequence number");
                if (!first) {
                    return std::unexpected{first.error()};
                }
                if (!cursor.consume(':')) {
                    return fail(cursor.column(), "expected ':' after the first sequence number");
                }
                const auto last = take_unsigned<std::uint32_t>(cursor, "a sequence number");
                if (!last) {
                    return std::unexpected{last.error()};
                }
                if (!cursor.consume('(')) {
                    return fail(cursor.column(), "expected '(length)' after first:last");
                }
                const auto length = take_unsigned<std::uint32_t>(cursor, "a length");
                if (!length) {
                    return std::unexpected{length.error()};
                }
                if (!cursor.consume(')')) {
                    return fail(cursor.column(), "expected ')' after the length");
                }
                if (*last < *first || *last - *first != *length) {
                    return fail(column,
                                "length " + std::to_string(*length) + " does not match first:last " +
                                    std::to_string(*first) + ":" + std::to_string(*last));
                }
                packet.first  = *first;
                packet.last   = *last;
                packet.length = *length;
                return {};
            }

            /// Packetdrill's names in ICMP code order.
            constexpr std::array<std::string_view, 16> unreachable_codes{"net_unreachable",
                                                                         "host_unreachable",
                                                                         "protocol_unreachable",
                                                                         "port_unreachable",
                                                                         "frag_needed",
                                                                         "source_route_failed",
                                                                         "net_unknown",
                                                                         "host_unknown",
                                                                         "source_host_isolated",
                                                                         "net_prohibited",
                                                                         "host_prohibited",
                                                                         "net_unreachable_for_tos",
                                                                         "host_unreachable_for_tos",
                                                                         "packet_filtered",
                                                                         "precedence_violation",
                                                                         "precedence_cutoff"};

            [[nodiscard]] std::expected<IcmpLine, ParseError> parse_icmp(Cursor& cursor) {
                cursor.skip_spaces();
                const auto column = cursor.column();
                const auto type   = cursor.take_word();
                IcmpLine line;
                if (type == "unreachable") {
                    cursor.skip_spaces();
                    const auto code_column = cursor.column();
                    const auto code        = cursor.take_word();
                    if (!code.empty()) {
                        const auto found = std::ranges::find(unreachable_codes, code);
                        if (found == unreachable_codes.end()) {
                            return fail(code_column, "unknown ICMP unreachable code '" + std::string{code} + "'");
                        }
                        line.code = static_cast<std::uint8_t>(found - unreachable_codes.begin());
                    }
                    cursor.skip_spaces();
                    if (line.code == std::to_underlying(wire::UnreachableCode::FragmentationNeeded) &&
                        cursor.peek() == 'm') {
                        const auto mtu_column = cursor.column();
                        if (cursor.take_word() != "mtu") {
                            return fail(mtu_column, "expected 'mtu' before the next-hop MTU");
                        }
                        const auto mtu = take_unsigned<std::uint16_t>(cursor, "an MTU");
                        if (!mtu) {
                            return std::unexpected{mtu.error()};
                        }
                        line.mtu = *mtu;
                    }
                } else if (type == "time_exceeded") {
                    line.type = wire::IcmpType::TimeExceeded;
                } else if (type == "parameter_problem") {
                    line.type = wire::IcmpType::ParameterProblem;
                } else if (type == "source_quench") {
                    line.type = wire::IcmpType::SourceQuench;
                } else if (type == "redirect") {
                    line.type = wire::IcmpType::Redirect;
                } else {
                    return fail(column, "unknown ICMP type '" + std::string{type} + "'");
                }
                cursor.skip_spaces();
                if (cursor.consume('[')) {
                    const auto start = cursor.column();
                    if (const auto range = parse_range(cursor, line); !range) {
                        return std::unexpected{range.error()};
                    }
                    if (line.length >
                        std::numeric_limits<std::uint16_t>::max() - wire::Ipv4Header::size - wire::TcpHeader::size) {
                        return fail(start, "quoted TCP segment exceeds the IPv4 length limit");
                    }
                    cursor.skip_spaces();
                    if (!cursor.consume(']')) {
                        return fail(cursor.column(), "expected ']' after the quoted segment");
                    }
                }
                if (!cursor.at_end()) {
                    return fail(cursor.column(), "unexpected '" + std::string{cursor.rest()} + "'");
                }
                return line;
            }

            template <typename T>
            [[nodiscard]] std::expected<void, ParseError>
            parse_field(Cursor& cursor, std::optional<T>& field, const std::string_view name) {
                if (field.has_value()) {
                    return fail(cursor.column(), "duplicate '" + std::string{name} + "'");
                }
                const auto value = take_unsigned<T>(cursor, "a number after '" + std::string{name} + "'");
                if (!value) {
                    return std::unexpected{value.error()};
                }
                field = *value;
                return {};
            }

            /// `ack n`, `win n` and `urg n`, in any order, each at most once.
            [[nodiscard]] std::expected<void, ParseError> parse_fields(Cursor& cursor, PacketLine& packet) {
                while (true) {
                    cursor.skip_spaces();
                    const std::size_t start     = cursor.position();
                    const std::string_view word = cursor.take_word();
                    std::expected<void, ParseError> result;
                    if (word == "ack") {
                        result = parse_field(cursor, packet.ack, word);
                    } else if (word == "win") {
                        result = parse_field(cursor, packet.window, word);
                    } else if (word == "urg") {
                        result = parse_field(cursor, packet.urgent, word);
                    } else {
                        cursor.move_to(start);
                        return {};
                    }
                    if (!result) {
                        return result;
                    }
                }
            }

            [[nodiscard]] std::expected<SackBlock, ParseError> parse_sack_block(Cursor& cursor) {
                const auto first = take_unsigned<std::uint32_t>(cursor, "a sack block");
                if (!first) {
                    return std::unexpected{first.error()};
                }
                if (!cursor.consume(':')) {
                    return fail(cursor.column(), "expected ':' in a sack block");
                }
                const auto last = take_unsigned<std::uint32_t>(cursor, "the end of a sack block");
                if (!last) {
                    return std::unexpected{last.error()};
                }
                return SackBlock{.first = *first, .last = *last};
            }

            [[nodiscard]] std::expected<void, ParseError> parse_timestamps(Cursor& cursor, TcpOption& option) {
                cursor.skip_spaces();
                if (!cursor.consume_text("val")) {
                    return fail(cursor.column(), "option TS needs a value");
                }
                const auto value = take_unsigned<std::uint32_t>(cursor, "a value after 'val'");
                if (!value) {
                    return std::unexpected{value.error()};
                }
                cursor.skip_spaces();
                if (!cursor.consume_text("ecr")) {
                    return fail(cursor.column(), "option TS needs an 'ecr' value");
                }
                const auto echo = take_unsigned<std::uint32_t>(cursor, "a value after 'ecr'");
                if (!echo) {
                    return std::unexpected{echo.error()};
                }
                option.value = *value;
                option.echo  = *echo;
                return {};
            }

            [[nodiscard]] std::expected<void, ParseError> parse_sack(Cursor& cursor, TcpOption& option) {
                cursor.skip_spaces();
                if (!Cursor::is_digit(cursor.peek())) {
                    return fail(cursor.column(), "option sack needs a value");
                }
                while (true) {
                    const auto block = parse_sack_block(cursor);
                    if (!block) {
                        return std::unexpected{block.error()};
                    }
                    option.blocks.push_back(*block);
                    if (cursor.peek() == ',' && Cursor::is_digit(cursor.peek_after_next())) {
                        // A comma separates options, so a block after one would be read as an unknown option.
                        return fail(cursor.column(), "sack blocks are separated by spaces, as in packetdrill");
                    }
                    cursor.skip_spaces();
                    if (!Cursor::is_digit(cursor.peek())) {
                        return {};
                    }
                }
            }

            /// The option's number, with the message the brief fixes when it is missing.
            template <typename T>
            [[nodiscard]] std::expected<T, ParseError> take_option_value(Cursor& cursor, const std::string_view name) {
                cursor.skip_spaces();
                if (!Cursor::is_digit(cursor.peek())) {
                    return fail(cursor.column(), "option " + std::string{name} + " needs a value");
                }
                return take_unsigned<T>(cursor, "a value");
            }

            [[nodiscard]] std::expected<TcpOption, ParseError> parse_option(Cursor& cursor) {
                cursor.skip_spaces();
                const std::size_t column    = cursor.column();
                const std::string_view name = cursor.take_word();
                TcpOption option;
                if (name == "nop") {
                    option.kind = TcpOption::Kind::Nop;
                } else if (name == "eol") {
                    option.kind = TcpOption::Kind::Eol;
                } else if (name == "sackOK") {
                    option.kind = TcpOption::Kind::SackPermitted;
                } else if (name == "mss") {
                    option.kind    = TcpOption::Kind::Mss;
                    const auto mss = take_option_value<std::uint16_t>(cursor, name);
                    if (!mss) {
                        return std::unexpected{mss.error()};
                    }
                    option.mss = *mss;
                } else if (name == "wscale") {
                    option.kind      = TcpOption::Kind::WindowScale;
                    const auto shift = take_option_value<std::uint8_t>(cursor, name);
                    if (!shift) {
                        return std::unexpected{shift.error()};
                    }
                    option.shift = *shift;
                } else if (name == "TS") {
                    option.kind = TcpOption::Kind::Timestamps;
                    if (const auto result = parse_timestamps(cursor, option); !result) {
                        return std::unexpected{result.error()};
                    }
                } else if (name == "sack") {
                    option.kind = TcpOption::Kind::Sack;
                    if (const auto result = parse_sack(cursor, option); !result) {
                        return std::unexpected{result.error()};
                    }
                } else {
                    return fail(column, "unknown option '" + std::string{name} + "'");
                }
                return option;
            }

            /// `<` already consumed: `...>` or comma-separated options, then `>`.
            [[nodiscard]] std::expected<Options, ParseError> parse_options(Cursor& cursor) {
                Options options;
                cursor.skip_spaces();
                if (cursor.consume_text("...")) {
                    options.any = true;
                } else {
                    while (true) {
                        const auto option = parse_option(cursor);
                        if (!option) {
                            return std::unexpected{option.error()};
                        }
                        options.list.push_back(*option);
                        cursor.skip_spaces();
                        if (!cursor.consume(',')) {
                            break;
                        }
                    }
                }
                cursor.skip_spaces();
                if (!cursor.consume('>')) {
                    return fail(cursor.column(), "expected '>' to close the options");
                }
                return options;
            }

            /// After the direction: flags, range, fields and options, then the end of the line.
            [[nodiscard]] std::expected<PacketLine, ParseError> parse_packet(Cursor& cursor,
                                                                             const Direction direction) {
                PacketLine packet;
                packet.direction = direction;
                cursor.skip_spaces();
                const auto flags = parse_flags(cursor);
                if (!flags) {
                    return std::unexpected{flags.error()};
                }
                packet.flags = *flags;
                if (const auto range = parse_range(cursor, packet); !range) {
                    return std::unexpected{range.error()};
                }
                if (const auto fields = parse_fields(cursor, packet); !fields) {
                    return std::unexpected{fields.error()};
                }
                cursor.skip_spaces();
                if (cursor.consume('<')) {
                    const auto options = parse_options(cursor);
                    if (!options) {
                        return std::unexpected{options.error()};
                    }
                    packet.options = *options;
                }
                if (!cursor.at_end()) {
                    return fail(cursor.column(), "unexpected '" + std::string{cursor.rest()} + "'");
                }
                return packet;
            }

            [[nodiscard]] std::expected<std::int64_t, ParseError> take_signed(Cursor& cursor,
                                                                              const std::string_view what) {
                cursor.skip_spaces();
                const bool negative = cursor.consume('-');
                const auto value    = take_unsigned<std::int64_t>(cursor, what);
                if (!value) {
                    return std::unexpected{value.error()};
                }
                return negative ? -*value : *value;
            }

            /// Text up to the `close` that matches an opener already consumed; the closer is consumed too.
            [[nodiscard]] std::expected<std::string, ParseError>
            take_enclosed(Cursor& cursor, const char open, const char close) {
                const std::size_t column = cursor.column();
                std::string text;
                int depth = 0;
                while (!cursor.rest().empty()) {
                    const char c = cursor.peek();
                    if (c == close && depth == 0) {
                        cursor.consume(close);
                        return text;
                    }
                    depth += c == open ? 1 : (c == close ? -1 : 0);
                    text  += c;
                    cursor.consume(c);
                }
                return fail(column, std::string{"expected '"} + close + "' to close '" + open + "'");
            }

            [[nodiscard]] std::expected<Argument, ParseError> parse_argument(Cursor& cursor) {
                cursor.skip_spaces();
                const std::size_t column = cursor.column();
                const char c             = cursor.peek();
                if (cursor.consume_text("...")) {
                    return Argument{.kind = Argument::Kind::Ellipsis};
                }
                if (c == '-' || Cursor::is_digit(c)) {
                    const auto value = take_signed(cursor, "an integer");
                    if (!value) {
                        return std::unexpected{value.error()};
                    }
                    return Argument{.kind = Argument::Kind::Integer, .integer = *value};
                }
                if (c == '[' || c == '"') {
                    cursor.consume(c);
                    const char close = c == '[' ? ']' : '"';
                    auto text        = take_enclosed(cursor, c == '[' ? '[' : '\0', close);
                    if (!text) {
                        return std::unexpected{text.error()};
                    }
                    return Argument{.kind = c == '[' ? Argument::Kind::Bracketed : Argument::Kind::String,
                                    .text = *std::move(text)};
                }
                const std::string_view word = cursor.take_word();
                if (word.empty() || word.contains('.')) {
                    return fail(column, "expected an argument");
                }
                return Argument{.kind = Argument::Kind::Word, .text = std::string{word}};
            }

            /// `(` consumed: arguments up to the closing `)`.
            [[nodiscard]] std::expected<std::vector<Argument>, ParseError> parse_arguments(Cursor& cursor) {
                std::vector<Argument> arguments;
                cursor.skip_spaces();
                if (cursor.consume(')')) {
                    return arguments;
                }
                while (true) {
                    auto argument = parse_argument(cursor);
                    if (!argument) {
                        return std::unexpected{argument.error()};
                    }
                    arguments.push_back(*std::move(argument));
                    cursor.skip_spaces();
                    if (cursor.consume(',')) {
                        continue;
                    }
                    if (cursor.consume(')')) {
                        return arguments;
                    }
                    return fail(cursor.column(), "expected ',' or ')' in the arguments");
                }
            }

            /// After the time: `name(args) = result [ERRNO [(note)]]`.
            [[nodiscard]] std::expected<CallLine, ParseError> parse_call(Cursor& cursor) {
                CallLine call;
                cursor.skip_spaces();
                const std::size_t column    = cursor.column();
                const std::string_view name = cursor.take_word();
                if (name.empty()) {
                    return fail(column, "expected a packet direction or a call");
                }
                call.name = std::string{name};
                if (!cursor.consume('(')) {
                    return fail(cursor.column(), "expected '(' after the call name");
                }
                auto arguments = parse_arguments(cursor);
                if (!arguments) {
                    return std::unexpected{arguments.error()};
                }
                call.arguments = *std::move(arguments);
                cursor.skip_spaces();
                if (!cursor.consume('=')) {
                    return fail(cursor.column(), "expected '=' after the call");
                }
                const auto result = take_signed(cursor, "a result");
                if (!result) {
                    return std::unexpected{result.error()};
                }
                call.result = *result;
                cursor.skip_spaces();
                call.error = std::string{cursor.take_word()};
                cursor.skip_spaces();
                if (!call.error.empty() && cursor.consume('(')) {
                    auto note = take_enclosed(cursor, '(', ')');
                    if (!note) {
                        return std::unexpected{note.error()};
                    }
                    call.note = *std::move(note);
                }
                if (!cursor.at_end()) {
                    return fail(cursor.column(), "unexpected '" + std::string{cursor.rest()} + "'");
                }
                return call;
            }

            /// A number of milliseconds for a `--tcp_*_ms` line.
            [[nodiscard]] std::expected<core::Duration, ParseError> take_milliseconds(Cursor& cursor) {
                const auto millis = take_unsigned<std::int64_t>(cursor, "a number of milliseconds");
                if (!millis) {
                    return std::unexpected{millis.error()};
                }
                return std::chrono::duration_cast<core::Duration>(std::chrono::milliseconds{*millis});
            }

            /// Parses the value with `take` and stores it in `field`; a field already set is a repeat.
            template <typename T, typename Take>
            [[nodiscard]] std::expected<void, ParseError> set_option(Cursor& cursor,
                                                                     std::optional<T>& field,
                                                                     const std::size_t column,
                                                                     const std::string_view name,
                                                                     Take&& take) {
                if (field) {
                    return fail(column, "option '--" + std::string{name} + "' given twice");
                }
                auto value = take(cursor);
                if (!value) {
                    return std::unexpected{value.error()};
                }
                field = *value;
                return {};
            }

            template <typename T>
            [[nodiscard]] std::expected<void, ParseError>
            set_count(Cursor& cursor, std::optional<T>& field, const std::size_t column, const std::string_view name) {
                return set_option(
                    cursor, field, column, name, [](Cursor& at) { return take_unsigned<T>(at, "a count"); });
            }

            [[nodiscard]] std::expected<void, ParseError> set_duration(Cursor& cursor,
                                                                       std::optional<core::Duration>& field,
                                                                       const std::size_t column,
                                                                       const std::string_view name) {
                return set_option(cursor, field, column, name, take_milliseconds);
            }

            [[nodiscard]] std::expected<bool, ParseError> take_flag(Cursor& cursor) {
                const auto value = take_unsigned<std::uint8_t>(cursor, "0 or 1");
                if (!value) {
                    return std::unexpected{value.error()};
                }
                if (*value > 1) {
                    return fail(cursor.column(), "expected 0 or 1");
                }
                return *value == 1;
            }

            [[nodiscard]] std::expected<CongestionChoice, ParseError> take_congestion(Cursor& cursor) {
                const std::size_t column     = cursor.column();
                const std::string_view value = cursor.take_word();
                if (value == "newreno") {
                    return CongestionChoice::NewReno;
                }
                if (value == "none") {
                    return CongestionChoice::None;
                }
                if (value == "both") {
                    return CongestionChoice::Both;
                }
                return fail(column, "expected newreno, none or both");
            }

            /// The value of `--name=`, applied to the script.
            [[nodiscard]] std::expected<void, ParseError> apply_option(Cursor& cursor,
                                                                       Script& script,
                                                                       bool& congestion_given,
                                                                       const std::size_t column,
                                                                       const std::string_view name) {
                ScriptTcpOptions& tcp = script.tcp;
                if (name == "tolerance_usecs") {
                    const auto micros = take_unsigned<std::int64_t>(cursor, "a number of microseconds");
                    if (!micros) {
                        return std::unexpected{micros.error()};
                    }
                    script.tolerance = std::chrono::duration_cast<core::Duration>(std::chrono::microseconds{*micros});
                    return {};
                }
                if (name == "tcp_rto_min_ms") {
                    return set_duration(cursor, tcp.rto_min, column, name);
                }
                if (name == "tcp_rto_max_ms") {
                    return set_duration(cursor, tcp.rto_max, column, name);
                }
                if (name == "tcp_rto_initial_ms") {
                    return set_duration(cursor, tcp.rto_initial, column, name);
                }
                if (name == "tcp_user_timeout_ms") {
                    return set_duration(cursor, tcp.user_timeout, column, name);
                }
                if (name == "tcp_retries") {
                    return set_count(cursor, tcp.retries, column, name);
                }
                if (name == "tcp_data_retries") {
                    return set_count(cursor, tcp.data_retries, column, name);
                }
                if (name == "tcp_released_retries") {
                    return set_count(cursor, tcp.released_retries, column, name);
                }
                if (name == "tcp_fin_wait2_timeout_ms") {
                    return set_duration(cursor, tcp.fin_wait2_timeout, column, name);
                }
                if (name == "tcp_time_wait_ms") {
                    return set_duration(cursor, tcp.time_wait, column, name);
                }
                if (name == "tcp_keepalive_idle_ms") {
                    return set_duration(cursor, tcp.keepalive_idle, column, name);
                }
                if (name == "tcp_keepalive_interval_ms") {
                    return set_duration(cursor, tcp.keepalive_interval, column, name);
                }
                if (name == "tcp_keepalive_probes") {
                    return set_count(cursor, tcp.keepalive_probes, column, name);
                }
                if (name == "tcp_retransmit_defers") {
                    return set_count(cursor, tcp.retransmit_defers, column, name);
                }
                if (name == "tcp_send_segments") {
                    return set_count(cursor, tcp.send_segments, column, name);
                }
                if (name == "tcp_timestamps") {
                    return set_option(cursor, tcp.timestamps, column, name, take_flag);
                }
                if (name == "tcp_receive_segments") {
                    return set_count(cursor, tcp.receive_segments, column, name);
                }
                if (name == "tcp_receive_window") {
                    return set_count(cursor, tcp.receive_window, column, name);
                }
                if (name == "tcp_sack") {
                    return set_option(cursor, tcp.sack, column, name, take_flag);
                }
                if (name == "tcp_window_scaling") {
                    return set_option(cursor, tcp.window_scaling, column, name, take_flag);
                }
                if (name == "tcp_delayed_ack_ms") {
                    return set_duration(cursor, tcp.delayed_ack, column, name);
                }
                if (name == "tcp_tail_probe_ack_delay_ms") {
                    return set_duration(cursor, tcp.tail_probe_ack_delay, column, name);
                }
                if (name == "tcp_challenge_ack_interval_ms") {
                    return set_duration(cursor, tcp.challenge_ack_interval, column, name);
                }
                if (name == "tcp_min_peer_mss") {
                    return set_count(cursor, tcp.min_peer_mss, column, name);
                }
                if (name == "congestion") {
                    if (congestion_given) {
                        return fail(column, "option '--congestion' given twice");
                    }
                    const auto choice = take_congestion(cursor);
                    if (!choice) {
                        return std::unexpected{choice.error()};
                    }
                    script.congestion = *choice;
                    congestion_given  = true;
                    return {};
                }
                return fail(column, "unknown option '--" + std::string{name} + "'");
            }

            constexpr std::array option_names{std::string_view{"tolerance_usecs"},
                                              std::string_view{"tcp_rto_min_ms"},
                                              std::string_view{"tcp_rto_max_ms"},
                                              std::string_view{"tcp_rto_initial_ms"},
                                              std::string_view{"tcp_user_timeout_ms"},
                                              std::string_view{"tcp_retries"},
                                              std::string_view{"tcp_data_retries"},
                                              std::string_view{"tcp_released_retries"},
                                              std::string_view{"tcp_fin_wait2_timeout_ms"},
                                              std::string_view{"tcp_time_wait_ms"},
                                              std::string_view{"tcp_keepalive_idle_ms"},
                                              std::string_view{"tcp_keepalive_interval_ms"},
                                              std::string_view{"tcp_keepalive_probes"},
                                              std::string_view{"tcp_retransmit_defers"},
                                              std::string_view{"tcp_send_segments"},
                                              std::string_view{"tcp_timestamps"},
                                              std::string_view{"tcp_receive_segments"},
                                              std::string_view{"tcp_receive_window"},
                                              std::string_view{"tcp_sack"},
                                              std::string_view{"tcp_window_scaling"},
                                              std::string_view{"tcp_delayed_ack_ms"},
                                              std::string_view{"tcp_tail_probe_ack_delay_ms"},
                                              std::string_view{"tcp_challenge_ack_interval_ms"},
                                              std::string_view{"tcp_min_peer_mss"},
                                              std::string_view{"congestion"}};

            [[nodiscard]] bool is_option(const std::string_view name) noexcept {
                return std::ranges::find(option_names, name) != option_names.end();
            }

            /// `--name=value`, applied to the script; only before its first event.
            [[nodiscard]] std::expected<void, ParseError>
            parse_option_line(Cursor& cursor, Script& script, bool& congestion_given) {
                const std::size_t column = cursor.column();
                if (!script.events.empty()) {
                    return fail(column, "an option line after the first event");
                }
                cursor.consume_text("--");
                const std::string_view name = cursor.take_word();
                if (!is_option(name)) {
                    return fail(column, "unknown option '--" + std::string{name} + "'");
                }
                if (!cursor.consume('=')) {
                    return fail(cursor.column(), "expected '=' after '--" + std::string{name} + "'");
                }
                if (auto applied = apply_option(cursor, script, congestion_given, column, name); !applied) {
                    return applied;
                }
                if (!cursor.at_end()) {
                    return fail(cursor.column(), "unexpected '" + std::string{cursor.rest()} + "'");
                }
                return {};
            }

            [[nodiscard]] std::string_view strip(std::string_view line) noexcept {
                if (const std::size_t comment = line.find("//"); comment != std::string_view::npos) {
                    line = line.substr(0, comment);
                }
                while (!line.empty() && (line.back() == ' ' || line.back() == '\t' || line.back() == '\r')) {
                    line.remove_suffix(1);
                }
                return line;
            }

            /// One stripped, non-empty line to an event; the line number is the caller's.
            [[nodiscard]] std::expected<Event, ParseError> parse_line(const std::string_view text) {
                Cursor cursor{text};
                cursor.skip_spaces();
                if (cursor.peek() == '`') {
                    return fail(cursor.column(),
                                "shell commands are not supported: the harness configures what defaults.sh would");
                }
                const auto time = parse_time(cursor);
                if (!time) {
                    return std::unexpected{time.error()};
                }
                cursor.skip_spaces();
                const char arrow = cursor.peek();
                if (arrow != '<' && arrow != '>') {
                    auto call = parse_call(cursor);
                    if (!call) {
                        return std::unexpected{call.error()};
                    }
                    return Event{.time = *time, .line = 0, .action = *std::move(call)};
                }
                cursor.consume(arrow);
                cursor.skip_spaces();
                const auto start = cursor.position();
                if (cursor.take_word() == "icmp") {
                    if (arrow != '<') {
                        return fail(start + 1, "outbound ICMP is not supported");
                    }
                    const auto icmp = parse_icmp(cursor);
                    if (!icmp) {
                        return std::unexpected{icmp.error()};
                    }
                    return Event{.time = *time, .line = 0, .action = *icmp};
                }
                cursor.move_to(start);
                auto packet = parse_packet(cursor, arrow == '<' ? Direction::Inbound : Direction::Outbound);
                if (!packet) {
                    return std::unexpected{packet.error()};
                }
                return Event{.time = *time, .line = 0, .action = *packet};
            }

        }  // namespace detail

    }  // namespace

    std::expected<Script, ParseError> parse_script(const std::string_view text) {
        Script script;
        std::size_t line_number = 0;
        std::size_t start       = 0;
        bool congestion_given   = false;
        while (start <= text.size()) {
            const std::size_t newline   = std::min(text.find('\n', start), text.size());
            const std::string_view line = detail::strip(text.substr(start, newline - start));
            start                       = newline + 1;
            ++line_number;
            if (std::ranges::all_of(line, [](const char c) { return c == ' ' || c == '\t'; })) {
                continue;
            }
            detail::Cursor cursor{line};
            cursor.skip_spaces();
            if (cursor.rest().starts_with("--")) {
                if (auto option = detail::parse_option_line(cursor, script, congestion_given); !option) {
                    ParseError error = option.error();
                    error.line       = line_number;
                    return std::unexpected{std::move(error)};
                }
                continue;
            }
            auto event = detail::parse_line(line);
            if (!event) {
                ParseError error = event.error();
                error.line       = line_number;
                return std::unexpected{std::move(error)};
            }
            event->line = line_number;
            script.events.push_back(*std::move(event));
        }
        return script;
    }

}  // namespace aloe::scenario
