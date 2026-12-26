#pragma once

#include <cmath>
#include <cstdint>
#include <format>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>

// Writing the small JSON answers an agent reads.
namespace gtg::agent::json {

// UTF-8 in and out. Quotes, backslashes and control characters are escaped, so
// no text can end its own string.
inline void AppendText(std::string& out, const std::string_view utf8) {
    out.push_back('"');
    for (const char c : utf8) {
        const auto byte = static_cast<unsigned char>(c);
        if (c == '"' || c == '\\') {
            out.push_back('\\');
            out.push_back(c);
        } else if (byte < 0x20 || byte == 0x7F) {
            std::format_to(std::back_inserter(out), "\\u{:04x}", byte);
        } else {
            out.push_back(c);
        }
    }
    out.push_back('"');
}

// One object, its members in the order they are added. The braces are written
// by the constructor and by Close.
class Object {
public:
    explicit Object(std::string& out) : out_(out) { out_.push_back('{'); }

    Object(const Object&) = delete;
    Object& operator=(const Object&) = delete;

    // The name and the colon; whatever is appended next is the value.
    std::string& Key(const std::string_view name) {
        if (!first_) out_.push_back(',');
        first_ = false;
        AppendText(out_, name);
        out_.push_back(':');
        return out_;
    }

    void Text(const std::string_view name, const std::string_view utf8) {
        AppendText(Key(name), utf8);
    }

    void Bool(const std::string_view name, const bool value) {
        Key(name) += value ? "true" : "false";
    }

    void Integer(const std::string_view name, const std::int64_t value) {
        std::format_to(std::back_inserter(Key(name)), "{}", value);
    }

    // One decimal; null for a value that is missing or not a number.
    void Number(const std::string_view name, const std::optional<double> value) {
        std::string& out = Key(name);
        if (value && std::isfinite(*value)) {
            std::format_to(std::back_inserter(out), "{:.1f}", *value);
        } else {
            out += "null";
        }
    }

    void Null(const std::string_view name) { Key(name) += "null"; }

    void Close() { out_.push_back('}'); }

private:
    std::string& out_;
    bool first_{true};
};

// `object` with one more member at its end. `value` is JSON.
[[nodiscard]] inline std::string With(std::string object, const std::string_view name,
                                      const std::string_view value) {
    if (object.size() < 2 || object.back() != '}') return object;
    object.pop_back();
    if (object.back() != '{') object.push_back(',');
    AppendText(object, name);
    object.push_back(':');
    object += value;
    object.push_back('}');
    return object;
}

// A refusal: a word for the program, a sentence for its reader.
[[nodiscard]] inline std::string Refusal(const std::string_view code,
                                         const std::string_view message) {
    std::string out;
    Object object(out);
    object.Text("error", code);
    object.Text("message", message);
    object.Close();
    return out;
}

}  // namespace gtg::agent::json
