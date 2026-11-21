#pragma once

#include <mediaserver/editor/editor_shell.hpp>

#include <string>
#include <string_view>
#include <utility>

namespace mediaserver::app {

// The Director's one line to the operator in the editor's status bar, with
// what kind of line it is. The kind travels with the text, so the editor
// colours a failure as a failure without reading the words.
//
// Assigning plain text says something happened, and always clears an older
// caution or error; caution() and error() say it did not. Appending keeps
// the kind the message already has.
class StatusMessage final {
public:
    StatusMessage() = default;
    StatusMessage(const char *text) : text_(text) {}
    StatusMessage(std::string text) noexcept : text_(std::move(text)) {}

    // The request was refused or needs a look; nothing is broken.
    [[nodiscard]] static StatusMessage caution(std::string text) noexcept {
        return StatusMessage{std::move(text), editor::StatusSeverity::Caution};
    }
    // Something failed: a save, a load, an import, a transaction.
    [[nodiscard]] static StatusMessage error(std::string text) noexcept {
        return StatusMessage{std::move(text), editor::StatusSeverity::Error};
    }

    StatusMessage &operator+=(std::string_view more) {
        text_.append(more);
        return *this;
    }
    StatusMessage &append(std::string_view more) { return *this += more; }

    [[nodiscard]] bool empty() const noexcept { return text_.empty(); }
    [[nodiscard]] const std::string &text() const noexcept { return text_; }
    [[nodiscard]] editor::StatusSeverity severity() const noexcept {
        return severity_;
    }

private:
    StatusMessage(std::string text, editor::StatusSeverity severity) noexcept
        : text_(std::move(text)), severity_(severity) {}

    std::string text_;
    editor::StatusSeverity severity_{editor::StatusSeverity::Info};
};

} // namespace mediaserver::app
