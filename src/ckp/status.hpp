#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// What GTG reads of cmdkeeper's `status` answer, and the rules it reads it by.
//
// cmdkeeper (ckp) supervises the owner's command lines and answers one JSON
// line per connection on its local pipe. Its protocol is its own (protocol 1:
// `{"ok":true,"data":{"jobs":[JobView, ...], ...}}`); this file is the part of
// it GTG depends on, so changing it is changing a contract with a program
// outside GTG.
//
// Any program of the same user can create that pipe first, so nothing here is
// trusted beyond display. The reader knows this one schema and nothing else:
// the answer is size-bounded and must be strict JSON (RFC 8259: no comments,
// no trailing commas, nothing after the value, well-formed UTF-8, no lone
// surrogates), its depth, strings and job count are bounded, and a key GTG
// reads may not appear twice. One malformed byte refuses the whole answer.
// Fields GTG does not read are checked and skipped; a state or kind it does
// not know makes a job not live rather than refusing the answer, so a newer
// cmdkeeper does not blank the view. Names lose control and direction
// characters.
namespace gtg::ckp {

inline constexpr std::size_t kMaxResponseBytes = 256 * 1024;
inline constexpr std::size_t kMaxJobs = 256;
inline constexpr std::size_t kMaxIdChars = 128;
inline constexpr std::size_t kMaxTitleChars = 128;

// A job's state in cmdkeeper's own words; the live ones are those of a run in
// progress (JobView::live in cmdkeeper).
enum class JobState : std::uint8_t {
    Starting,
    Running,
    Ready,
    Stopping,
    Detected,
    NotLive,   // idle, failed, stopped, or a state this GTG does not know
};

[[nodiscard]] constexpr bool Live(const JobState state) noexcept {
    return state != JobState::NotLive;
}

enum class JobKind : std::uint8_t { Controller, Foreground, Other };

struct Job {
    std::wstring id;
    // Cleaned and cut; the id when cmdkeeper has none.
    std::wstring title;
    JobKind kind{JobKind::Other};
    bool wsl{};
    JobState state{JobState::NotLive};
    // The process cmdkeeper names for the run: a controller's server, a
    // foreground job's root, a window job's program.
    std::optional<std::uint32_t> pid;
    // When the run started, Unix milliseconds.
    std::optional<std::int64_t> started_ms;
    bool window{};

    [[nodiscard]] bool operator==(const Job&) const = default;
};

struct Status {
    std::vector<Job> jobs;   // every job, live or not, in cmdkeeper's order

    [[nodiscard]] bool operator==(const Status&) const = default;
};

// The parsed answer: what the reader made of it, or why it was refused.
struct ParsedStatus {
    std::optional<Status> status;
    std::string error;
};

namespace status_detail {

// Root, data, jobs, a job, its groups and a group are six; the rest is room
// for an object a newer cmdkeeper adds to a field GTG skips.
inline constexpr int kMaxDepth = 16;
// The answer's size is the bound that matters; this one only keeps a long
// field GTG does not read from refusing the answer.
inline constexpr std::size_t kMaxStringBytes = 64 * 1024;

// Characters a shown name must not carry: controls, and the direction marks
// and overrides that would let a name display as something other than it is.
[[nodiscard]] constexpr bool Unprintable(const char32_t c) noexcept {
    return c < 0x20 || (c >= 0x7F && c <= 0x9F) || (c >= 0x202A && c <= 0x202E) ||
           (c >= 0x2066 && c <= 0x2069) || c == 0x200E || c == 0x200F || c == 0x061C ||
           c == 0x2028 || c == 0x2029 || c == 0xFEFF;
}

// Well-formed UTF-8 (the reader checked it) to UTF-16, cleaned, spaces
// trimmed, cut at `limit` UTF-16 units without splitting a surrogate pair.
[[nodiscard]] inline std::wstring CleanText(const std::string_view utf8, const std::size_t limit) {
    std::wstring out;
    std::size_t i = 0;
    while (i < utf8.size()) {
        const auto lead = static_cast<std::uint8_t>(utf8[i]);
        char32_t code = lead;
        std::size_t extra = 0;
        if (lead >= 0xF0) {
            code = lead & 0x07u;
            extra = 3;
        } else if (lead >= 0xE0) {
            code = lead & 0x0Fu;
            extra = 2;
        } else if (lead >= 0xC0) {
            code = lead & 0x1Fu;
            extra = 1;
        }
        if (extra > utf8.size() - i - 1) break;
        for (std::size_t k = 1; k <= extra; ++k) {
            code = (code << 6) | (static_cast<std::uint8_t>(utf8[i + k]) & 0x3Fu);
        }
        i += extra + 1;
        if (Unprintable(code)) continue;
        if (code >= 0x10000) {
            if (out.size() + 2 > limit) break;
            code -= 0x10000;
            out.push_back(static_cast<wchar_t>(0xD800 + (code >> 10)));
            out.push_back(static_cast<wchar_t>(0xDC00 + (code & 0x3FF)));
            continue;
        }
        if (out.size() + 1 > limit) break;
        out.push_back(static_cast<wchar_t>(code));
    }
    const auto first = out.find_first_not_of(L' ');
    if (first == std::wstring::npos) return {};
    const auto last = out.find_last_not_of(L' ');
    return out.substr(first, last - first + 1);
}

[[nodiscard]] inline JobState StateOf(const std::string_view text) noexcept {
    if (text == "starting") return JobState::Starting;
    if (text == "running") return JobState::Running;
    if (text == "ready") return JobState::Ready;
    if (text == "stopping") return JobState::Stopping;
    if (text == "detected") return JobState::Detected;
    return JobState::NotLive;
}

[[nodiscard]] inline JobKind KindOf(const std::string_view text) noexcept {
    if (text == "controller") return JobKind::Controller;
    if (text == "foreground") return JobKind::Foreground;
    return JobKind::Other;
}

inline void AppendUtf8(std::string& out, const char32_t code) {
    if (code < 0x80) {
        out.push_back(static_cast<char>(code));
    } else if (code < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (code >> 6)));
        out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
    } else if (code < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (code >> 12)));
        out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (code >> 18)));
        out.push_back(static_cast<char>(0x80 | ((code >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
    }
}

// A whole number as JSON writes it, or why it is not one.
struct Number {
    bool whole{};      // no fraction, no exponent
    bool negative{};
    bool fits{true};   // the magnitude fits in 63 bits
    std::uint64_t magnitude{};
};

// The strict JSON grammar over one answer, position by position. Every
// method returns false at the first byte that is not what the grammar or a
// bound allows, and the cursor then says where.
class Cursor {
public:
    explicit Cursor(const std::string_view text) noexcept : text_(text) {}

    [[nodiscard]] std::size_t Position() const noexcept { return pos_; }

    void Space() noexcept {
        while (pos_ < text_.size() && (text_[pos_] == ' ' || text_[pos_] == '\t' ||
                                       text_[pos_] == '\n' || text_[pos_] == '\r')) {
            ++pos_;
        }
    }

    [[nodiscard]] bool AtEnd() noexcept {
        Space();
        return pos_ == text_.size();
    }

    // The next significant byte is `c`: consume it.
    [[nodiscard]] bool Eat(const char c) noexcept {
        Space();
        if (pos_ == text_.size() || text_[pos_] != c) return false;
        ++pos_;
        return true;
    }

    [[nodiscard]] bool Next(const char c) noexcept {
        Space();
        return pos_ < text_.size() && text_[pos_] == c;
    }

    [[nodiscard]] bool Literal(const std::string_view word) noexcept {
        Space();
        if (text_.substr(pos_, word.size()) != word) return false;
        pos_ += word.size();
        return true;
    }

    [[nodiscard]] bool Null() noexcept { return Literal("null"); }

    [[nodiscard]] bool Bool(bool& out) noexcept {
        if (Literal("true")) {
            out = true;
            return true;
        }
        if (Literal("false")) {
            out = false;
            return true;
        }
        return false;
    }

    // A string, unescaped into `out` (UTF-8), or only checked when `out` is
    // null.
    [[nodiscard]] bool String(std::string* out) {
        if (!Eat('"')) return false;
        std::size_t length = 0;
        while (pos_ < text_.size()) {
            const auto byte = static_cast<std::uint8_t>(text_[pos_++]);
            if (byte == '"') return true;
            if (byte == '\\') {
                if (!Escape(out, length)) return false;
            } else if (byte < 0x20) {
                return false;
            } else if (byte < 0x80) {
                ++length;
                if (out != nullptr) out->push_back(static_cast<char>(byte));
            } else if (!Sequence(byte, out, length)) {
                return false;
            }
            if (length > kMaxStringBytes) return false;
        }
        return false;
    }

    [[nodiscard]] bool NumberValue(Number& out) noexcept {
        Space();
        out = {};
        if (pos_ < text_.size() && text_[pos_] == '-') {
            out.negative = true;
            ++pos_;
        }
        if (pos_ == text_.size() || !Digit(text_[pos_])) return false;
        if (text_[pos_] == '0') {
            ++pos_;
        } else {
            while (pos_ < text_.size() && Digit(text_[pos_])) {
                const auto digit = static_cast<std::uint64_t>(text_[pos_] - '0');
                if (out.magnitude > (0x7FFF'FFFF'FFFF'FFFFULL - digit) / 10) out.fits = false;
                if (out.fits) out.magnitude = out.magnitude * 10 + digit;
                ++pos_;
            }
        }
        out.whole = true;
        if (pos_ < text_.size() && text_[pos_] == '.') {
            out.whole = false;
            ++pos_;
            if (pos_ == text_.size() || !Digit(text_[pos_])) return false;
            while (pos_ < text_.size() && Digit(text_[pos_]))
                ++pos_;
        }
        if (pos_ < text_.size() && (text_[pos_] == 'e' || text_[pos_] == 'E')) {
            out.whole = false;
            ++pos_;
            if (pos_ < text_.size() && (text_[pos_] == '+' || text_[pos_] == '-')) ++pos_;
            if (pos_ == text_.size() || !Digit(text_[pos_])) return false;
            while (pos_ < text_.size() && Digit(text_[pos_]))
                ++pos_;
        }
        return true;
    }

    // Any value, checked and dropped.
    [[nodiscard]] bool Skip(const int depth) {
        if (depth > kMaxDepth) return false;
        if (Eat('{')) {
            if (Eat('}')) return true;
            do {
                if (!String(nullptr) || !Eat(':') || !Skip(depth + 1)) return false;
            } while (Eat(','));
            return Eat('}');
        }
        if (Eat('[')) {
            if (Eat(']')) return true;
            do {
                if (!Skip(depth + 1)) return false;
            } while (Eat(','));
            return Eat(']');
        }
        if (Next('"')) return String(nullptr);
        bool flag = false;
        if (Null() || Bool(flag)) return true;
        Number number;
        return NumberValue(number);
    }

private:
    [[nodiscard]] static bool Digit(const char c) noexcept { return c >= '0' && c <= '9'; }

    [[nodiscard]] bool Hex4(char32_t& out) noexcept {
        if (text_.size() - pos_ < 4) return false;
        out = 0;
        for (int i = 0; i < 4; ++i) {
            const char c = text_[pos_++];
            out <<= 4;
            if (c >= '0' && c <= '9') {
                out |= static_cast<char32_t>(c - '0');
            } else if (c >= 'a' && c <= 'f') {
                out |= static_cast<char32_t>(c - 'a' + 10);
            } else if (c >= 'A' && c <= 'F') {
                out |= static_cast<char32_t>(c - 'A' + 10);
            } else {
                return false;
            }
        }
        return true;
    }

    [[nodiscard]] bool Escape(std::string* out, std::size_t& length) {
        if (pos_ == text_.size()) return false;
        const char kind = text_[pos_++];
        char32_t code = 0;
        switch (kind) {
            case '"':
            case '\\':
            case '/':
                code = static_cast<char32_t>(kind);
                break;
            case 'b':
                code = 0x08;
                break;
            case 'f':
                code = 0x0C;
                break;
            case 'n':
                code = 0x0A;
                break;
            case 'r':
                code = 0x0D;
                break;
            case 't':
                code = 0x09;
                break;
            case 'u': {
                if (!Hex4(code)) return false;
                if (code >= 0xDC00 && code <= 0xDFFF) return false;
                if (code >= 0xD800 && code <= 0xDBFF) {
                    // Only as the first half of a pair.
                    char32_t low = 0;
                    if (text_.size() - pos_ < 2 || text_[pos_] != '\\' || text_[pos_ + 1] != 'u')
                        return false;
                    pos_ += 2;
                    if (!Hex4(low) || low < 0xDC00 || low > 0xDFFF) return false;
                    code = 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
                }
                break;
            }
            default:
                return false;
        }
        length += code < 0x80 ? 1 : code < 0x800 ? 2 : code < 0x10000 ? 3 : 4;
        if (out != nullptr) AppendUtf8(*out, code);
        return true;
    }

    // One multi-byte UTF-8 sequence whose lead byte was just read: no
    // overlong forms, no surrogates, nothing past U+10FFFF.
    [[nodiscard]] bool Sequence(const std::uint8_t lead, std::string* out, std::size_t& length) {
        std::size_t extra = 0;
        char32_t code = 0;
        char32_t least = 0;
        if (lead >= 0xC2 && lead <= 0xDF) {
            extra = 1;
            code = lead & 0x1Fu;
            least = 0x80;
        } else if (lead >= 0xE0 && lead <= 0xEF) {
            extra = 2;
            code = lead & 0x0Fu;
            least = 0x800;
        } else if (lead >= 0xF0 && lead <= 0xF4) {
            extra = 3;
            code = lead & 0x07u;
            least = 0x10000;
        } else {
            return false;
        }
        if (text_.size() - pos_ < extra) return false;
        for (std::size_t k = 0; k < extra; ++k) {
            const auto next = static_cast<std::uint8_t>(text_[pos_ + k]);
            if ((next & 0xC0u) != 0x80u) return false;
            code = (code << 6) | (next & 0x3Fu);
        }
        if (code < least || code > 0x10FFFF || (code >= 0xD800 && code <= 0xDFFF)) return false;
        if (out != nullptr) out->append(text_.substr(pos_ - 1, extra + 1));
        pos_ += extra;
        length += extra + 1;
        return true;
    }

    std::string_view text_;
    std::size_t pos_{};
};

// A member GTG reads: a string or null.
[[nodiscard]] inline bool StringOrNull(Cursor& cursor, std::optional<std::string>& out) {
    out.reset();
    if (cursor.Null()) return true;
    std::string text;
    if (!cursor.String(&text)) return false;
    out = std::move(text);
    return true;
}

// A member GTG reads: a whole number in [0, high] or null.
[[nodiscard]] inline bool WholeOrNull(Cursor& cursor, const std::uint64_t high,
                                      std::optional<std::uint64_t>& out) {
    out.reset();
    if (cursor.Null()) return true;
    Number number;
    if (!cursor.NumberValue(number) || !number.whole || !number.fits) return false;
    if (number.negative && number.magnitude != 0) return false;
    if (number.magnitude > high) return false;
    out = number.magnitude;
    return true;
}

[[nodiscard]] inline bool BoolOrNull(Cursor& cursor, bool& out) {
    out = false;
    return cursor.Null() || cursor.Bool(out);
}

// One JobView. `error` names what was wrong, for the journal.
[[nodiscard]] inline bool ReadJob(Cursor& cursor, const int depth, Job& job, std::string& error) {
    enum : unsigned {
        kId = 1u << 0,
        kTitle = 1u << 1,
        kKind = 1u << 2,
        kHost = 1u << 3,
        kState = 1u << 4,
        kPid = 1u << 5,
        kStarted = 1u << 6,
        kWindow = 1u << 7,
    };

    if (!cursor.Eat('{')) {
        error = "a job is not an object";
        return false;
    }
    unsigned seen = 0;
    std::optional<std::string> id;
    std::optional<std::string> title;
    std::optional<std::string> state;
    const auto once = [&](const unsigned bit) {
        if ((seen & bit) != 0) {
            error = "a job repeats a key";
            return false;
        }
        seen |= bit;
        return true;
    };
    if (!cursor.Eat('}')) {
        do {
            std::string key;
            if (!cursor.String(&key) || !cursor.Eat(':')) {
                error = "malformed job";
                return false;
            }
            bool good = true;
            if (key == "id") {
                good = once(kId) && StringOrNull(cursor, id);
            } else if (key == "title") {
                good = once(kTitle) && StringOrNull(cursor, title);
            } else if (key == "kind") {
                std::optional<std::string> kind;
                good = once(kKind) && StringOrNull(cursor, kind);
                if (good && kind) job.kind = KindOf(*kind);
            } else if (key == "host") {
                std::optional<std::string> host;
                good = once(kHost) && StringOrNull(cursor, host);
                job.wsl = good && host && *host == "wsl";
            } else if (key == "state") {
                good = once(kState) && StringOrNull(cursor, state);
            } else if (key == "pid") {
                std::optional<std::uint64_t> pid;
                good = once(kPid) && WholeOrNull(cursor, 0xFFFF'FFFFULL, pid);
                if (good && pid && *pid != 0) job.pid = static_cast<std::uint32_t>(*pid);
            } else if (key == "started_ms") {
                std::optional<std::uint64_t> started;
                good = once(kStarted) && WholeOrNull(cursor, 0x7FFF'FFFF'FFFF'FFFFULL, started);
                if (good && started) job.started_ms = static_cast<std::int64_t>(*started);
            } else if (key == "window") {
                good = once(kWindow) && BoolOrNull(cursor, job.window);
            } else {
                good = cursor.Skip(depth + 1);
            }
            if (!good) {
                if (error.empty()) error = "a job's " + key.substr(0, 32) + " is not readable";
                return false;
            }
        } while (cursor.Eat(','));
        if (!cursor.Eat('}')) {
            error = "malformed job";
            return false;
        }
    }
    if (!id || !state) {
        error = "a job has no id or no state";
        return false;
    }
    job.id = CleanText(*id, kMaxIdChars);
    if (job.id.empty()) {
        error = "a job's id is empty";
        return false;
    }
    if (title) job.title = CleanText(*title, kMaxTitleChars);
    if (job.title.empty()) job.title = job.id;
    job.state = StateOf(*state);
    return true;
}

[[nodiscard]] inline bool ReadJobs(Cursor& cursor, const int depth, std::vector<Job>& jobs,
                                   std::string& error) {
    if (!cursor.Eat('[')) {
        error = "jobs is not an array";
        return false;
    }
    if (cursor.Eat(']')) return true;
    do {
        if (jobs.size() == kMaxJobs) {
            error = "too many jobs";
            return false;
        }
        Job job;
        if (!ReadJob(cursor, depth + 1, job, error)) return false;
        jobs.push_back(std::move(job));
    } while (cursor.Eat(','));
    if (!cursor.Eat(']')) {
        error = "malformed jobs";
        return false;
    }
    return true;
}

[[nodiscard]] inline bool ReadData(Cursor& cursor, const int depth, Status& status,
                                   std::string& error) {
    if (!cursor.Eat('{')) {
        error = "data is not an object";
        return false;
    }
    bool jobs = false;
    if (!cursor.Eat('}')) {
        do {
            std::string key;
            if (!cursor.String(&key) || !cursor.Eat(':')) {
                error = "malformed data";
                return false;
            }
            if (key == "jobs") {
                if (jobs) {
                    error = "data repeats jobs";
                    return false;
                }
                jobs = true;
                if (!ReadJobs(cursor, depth + 1, status.jobs, error)) return false;
            } else if (!cursor.Skip(depth + 1)) {
                error = "malformed data";
                return false;
            }
        } while (cursor.Eat(','));
        if (!cursor.Eat('}')) {
            error = "malformed data";
            return false;
        }
    }
    if (!jobs) {
        error = "no jobs";
        return false;
    }
    return true;
}

}  // namespace status_detail

// One `status` answer line, without its newline.
[[nodiscard]] inline ParsedStatus ParseStatus(const std::string_view line) {
    using status_detail::Cursor;
    ParsedStatus out;
    const auto refuse = [&](std::string why, const Cursor* cursor) {
        if (cursor != nullptr) why += " at byte " + std::to_string(cursor->Position());
        out.status.reset();
        out.error = std::move(why);
        return out;
    };
    if (line.size() > kMaxResponseBytes) return refuse("answer too large", nullptr);
    try {
        Cursor cursor(line);
        if (!cursor.Eat('{')) return refuse("answer is not an object", &cursor);
        bool ok = false;
        bool seen_ok = false;
        bool seen_data = false;
        Status status;
        std::string error;
        if (!cursor.Eat('}')) {
            do {
                std::string key;
                if (!cursor.String(&key) || !cursor.Eat(':'))
                    return refuse("malformed answer", &cursor);
                if (key == "ok") {
                    if (seen_ok || !cursor.Bool(ok)) return refuse("malformed ok", &cursor);
                    seen_ok = true;
                } else if (key == "data") {
                    if (seen_data) return refuse("answer repeats data", &cursor);
                    seen_data = true;
                    if (!status_detail::ReadData(cursor, 2, status, error))
                        return refuse(error, &cursor);
                } else if (!cursor.Skip(2)) {
                    return refuse("malformed answer", &cursor);
                }
            } while (cursor.Eat(','));
            if (!cursor.Eat('}')) return refuse("malformed answer", &cursor);
        }
        if (!cursor.AtEnd()) return refuse("data after the answer", &cursor);
        if (!seen_ok || !ok) return refuse("answer is not ok", nullptr);
        if (!seen_data) return refuse("no data", nullptr);
        out.status = std::move(status);
        return out;
    } catch (...) {
        return refuse("out of memory", nullptr);
    }
}

// The live jobs of an answer, in its order.
[[nodiscard]] inline std::vector<Job> LiveJobs(const Status& status) {
    std::vector<Job> live;
    for (const Job& job : status.jobs) {
        if (Live(job.state)) live.push_back(job);
    }
    return live;
}

// The pipe of cmdkeeper's per-user daemon for `user`: the user name folded as
// cmdkeeper folds it -- ASCII letters and digits lowercased, every other
// character, one per code point, a hyphen.
[[nodiscard]] inline std::wstring PipeNameFor(const std::wstring_view user) {
    std::wstring folded;
    for (std::size_t i = 0; i < user.size(); ++i) {
        const wchar_t c = user[i];
        if ((c >= L'a' && c <= L'z') || (c >= L'0' && c <= L'9')) {
            folded.push_back(c);
        } else if (c >= L'A' && c <= L'Z') {
            folded.push_back(static_cast<wchar_t>(c - L'A' + L'a'));
        } else {
            folded.push_back(L'-');
            // A surrogate pair is one code point.
            if (c >= 0xD800 && c <= 0xDBFF && i + 1 < user.size() && user[i + 1] >= 0xDC00 &&
                user[i + 1] <= 0xDFFF) {
                ++i;
            }
        }
    }
    return L"\\\\.\\pipe\\cmdkeeper-" + folded;
}

}  // namespace gtg::ckp
