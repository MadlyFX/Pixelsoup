#include "status_message.hpp"

#include <array>
#include <exception>
#include <iostream>
#include <stdexcept>
#include <string>
#include <utility>

namespace {

namespace app = mediaserver::app;
namespace editor = mediaserver::editor;

#define CHECK(condition)                                                    \
    do {                                                                    \
        if (!(condition)) {                                                 \
            throw std::runtime_error{"check failed: " #condition};         \
        }                                                                   \
    } while (false)

void plain_text_is_information() {
    app::StatusMessage message;
    CHECK(message.empty());
    CHECK(message.severity() == editor::StatusSeverity::Info);

    message = "ASSET IMPORTED";
    CHECK(message.text() == "ASSET IMPORTED");
    CHECK(message.severity() == editor::StatusSeverity::Info);

    message = std::string{"PROJECT SAVED"};
    CHECK(message.text() == "PROJECT SAVED");
    CHECK(message.severity() == editor::StatusSeverity::Info);
}

void a_refusal_and_a_failure_keep_their_kind() {
    app::StatusMessage message =
        app::StatusMessage::caution("KEY PASTE - CLIPBOARD EMPTY");
    CHECK(message.text() == "KEY PASTE - CLIPBOARD EMPTY");
    CHECK(message.severity() == editor::StatusSeverity::Caution);

    message = app::StatusMessage::error("AUTOSAVE FAILED - SAVE THE PROJECT");
    CHECK(message.text() == "AUTOSAVE FAILED - SAVE THE PROJECT");
    CHECK(message.severity() == editor::StatusSeverity::Error);
}

// A failure does not outlive its message: the next plain line is not red.
void the_next_plain_message_clears_an_older_failure() {
    app::StatusMessage message =
        app::StatusMessage::error("ASSET IMPORT FAILED - NOT ENOUGH MEMORY");
    message = "ASSET IMPORTED";
    CHECK(message.severity() == editor::StatusSeverity::Info);

    message = app::StatusMessage::caution("LAYER REORDER REJECTED");
    message = std::string{"TIMELINE EDIT APPLIED"};
    CHECK(message.severity() == editor::StatusSeverity::Info);
}

// "ASSET IMPORT FAILED - " and then the file's name is still a failure.
void appending_keeps_the_kind() {
    app::StatusMessage message =
        app::StatusMessage::error("ASSET IMPORT FAILED - ");
    message.append("plate_07.mov");
    CHECK(message.text() == "ASSET IMPORT FAILED - plate_07.mov");
    CHECK(message.severity() == editor::StatusSeverity::Error);

    app::StatusMessage recalled{"SELECTION SET RECALLED - 4"};
    recalled += std::string{" / 2 SKIPPED"};
    CHECK(recalled.text() == "SELECTION SET RECALLED - 4 / 2 SKIPPED");
    CHECK(recalled.severity() == editor::StatusSeverity::Info);
}

// Either arm of a choice carries its own kind through the assignment.
void a_choice_between_outcomes_carries_each_kind() {
    for (const bool ready : {true, false}) {
        app::StatusMessage message =
            app::StatusMessage::error("ASSET CHECK COULD NOT START");
        message = ready ? app::StatusMessage{"ASSETS VERIFIED"}
                        : app::StatusMessage::caution(
                              "ASSETS INCOMPLETE - SEE LIBRARY");
        CHECK(message.severity() == (ready ? editor::StatusSeverity::Info
                                           : editor::StatusSeverity::Caution));
        CHECK(message.text() == (ready ? "ASSETS VERIFIED"
                                       : "ASSETS INCOMPLETE - SEE LIBRARY"));
    }
}

struct Test final {
    const char* name;
    void (*run)();
};

} // namespace

int main() {
    const std::array<Test, 5U> cases{{
        {"plain text is information", plain_text_is_information},
        {"a refusal and a failure keep their kind",
         a_refusal_and_a_failure_keep_their_kind},
        {"the next plain message clears an older failure",
         the_next_plain_message_clears_an_older_failure},
        {"appending keeps the kind", appending_keeps_the_kind},
        {"a choice between outcomes carries each kind",
         a_choice_between_outcomes_carries_each_kind},
    }};
    std::size_t failures = 0U;
    for (const Test& test : cases) {
        try {
            test.run();
            std::cout << "[pass] " << test.name << '\n';
        } catch (const std::exception& error) {
            ++failures;
            std::cerr << "[fail] " << test.name << ": " << error.what()
                      << '\n';
        }
    }
    std::cout << cases.size() - failures << '/' << cases.size()
              << " tests passed\n";
    return failures == 0U ? 0 : 1;
}
