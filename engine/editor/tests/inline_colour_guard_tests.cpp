#include <algorithm>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// docs/ui-design.md: every colour in a panel comes from gui::Theme, with a
// comment saying what it means and a night value. This scans the editor's
// sources for a colour written as numbers - `gui::UiColor{0.2F, ...}` - and
// fails on any that is not in the short list below, so a new inline colour is
// caught where it is added instead of in the next audit.
//
// The source directory arrives as the first argument (CTest passes it).
namespace {

namespace fs = std::filesystem;

// The colours that stay written out, by file (relative to engine/editor) and
// literal text, with how many times each appears there. Each is a picture,
// not a meaning, so it has no place in the theme. A count that drops means
// the entry is stale: remove it.
struct Allowed final {
  std::string_view file;
  std::string_view literal;
  std::size_t count;
};
constexpr Allowed allowed[] = {
    // Plain white image tints with alpha: they fade a picture, they do not
    // colour anything. The filmstrip under the Asset Viewer's scrub bar...
    {"src/asset_viewer_panel.cpp", "gui::UiColor{1.0F, 1.0F, 1.0F, 0.55F}", 1U},
    // ...and the picture carried by a drag ghost, here and in the Library.
    {"src/asset_viewer_panel.cpp", "gui::UiColor{1.0F, 1.0F, 1.0F, 0.82F}", 1U},
    {"src/library_panel.cpp", "gui::UiColor{1.0F, 1.0F, 1.0F, 0.82F}", 1U},
    // Pure black behind the picture, where an unlit wall is black: the
    // Program card's thumbnail in the show bar, and the Program view.
    {"src/shell/shell_chrome.cpp", "gui::UiColor{0.0F, 0.0F, 0.0F, 1.0F}", 1U},
    {"src/shell/shell_panels_viewports.cpp",
     "gui::UiColor{0.0F, 0.0F, 0.0F, 1.0F}", 1U},
    // Fully transparent: the "None" entry of the highlight colour menu,
    // which has no colour to show.
    {"src/scene_panel.cpp", "gui::UiColor{0.0F, 0.0F, 0.0F, 0.0F}", 1U},
};

[[nodiscard]] std::string read_file(const fs::path &path) {
  std::ifstream in{path, std::ios::binary};
  return std::string{std::istreambuf_iterator<char>{in},
                     std::istreambuf_iterator<char>{}};
}

// "gui::UiColor{ 1.0F,1.0F }" and the like read as one spelling: spaces
// after commas, none inside the braces.
[[nodiscard]] std::string normalised(std::string_view text) {
  std::string out;
  for (const char c : text) {
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
      continue;
    }
    out += c;
    if (c == ',') {
      out += ' ';
    }
  }
  return out;
}

struct Found final {
  std::string literal;
  std::size_t line{};
};

// Every `UiColor{<number>` in `text`, as written up to its closing brace.
[[nodiscard]] std::vector<Found> numeric_colours(const std::string &text) {
  std::vector<Found> found;
  constexpr std::string_view name = "UiColor";
  std::size_t at = text.find(name);
  while (at != std::string::npos) {
    std::size_t cursor = at + name.size();
    while (cursor < text.size() && (text[cursor] == ' ' || text[cursor] == '\t')) {
      ++cursor;
    }
    if (cursor < text.size() && text[cursor] == '{') {
      std::size_t first = cursor + 1U;
      while (first < text.size() &&
             (text[first] == ' ' || text[first] == '\t' ||
              text[first] == '\r' || text[first] == '\n')) {
        ++first;
      }
      const bool numeric =
          first < text.size() &&
          ((text[first] >= '0' && text[first] <= '9') || text[first] == '.' ||
           text[first] == '-');
      const std::size_t close = text.find('}', first);
      if (numeric && close != std::string::npos) {
        // Report the qualified spelling either way.
        std::size_t begin = at;
        if (begin >= 5U && text.compare(begin - 5U, 5U, "gui::") == 0) {
          begin -= 5U;
        }
        Found entry{};
        entry.literal = normalised(
            std::string_view{text}.substr(begin, close + 1U - begin));
        if (entry.literal.rfind("gui::", 0U) != 0U) {
          entry.literal.insert(0U, "gui::");
        }
        entry.line = 1U + static_cast<std::size_t>(std::count(
                              text.begin(),
                              text.begin() + static_cast<std::ptrdiff_t>(at),
                              '\n'));
        found.push_back(std::move(entry));
      }
    }
    at = text.find(name, at + name.size());
  }
  return found;
}

[[nodiscard]] bool scanned(const fs::path &path) {
  const std::string extension = path.extension().string();
  return extension == ".cpp" || extension == ".hpp" || extension == ".h" ||
         extension == ".inl";
}

// The scanner itself, on text written for it: what it must find and what it
// must leave alone.
void scanner_finds_numeric_colours_only() {
  const std::string sample =
      "a(gui::UiColor{0.5F, 0.25F, 1.0F, 1.0F});\n"
      "b(gui::UiColor{ctx.theme().text});\n"
      "c(gui::UiColor{\n    .3F, 1.0F, 1.0F, 1.0F});\n"
      "gui::UiColor named{0.1F, 0.1F, 0.1F, 1.0F};\n";
  const std::vector<Found> found = numeric_colours(sample);
  if (found.size() != 2U ||
      found[0].literal != "gui::UiColor{0.5F, 0.25F, 1.0F, 1.0F}" ||
      found[0].line != 1U ||
      found[1].literal != "gui::UiColor{.3F, 1.0F, 1.0F, 1.0F}" ||
      found[1].line != 3U) {
    throw std::runtime_error{"the scanner misread its own sample"};
  }
}

void editor_sources_take_colours_from_the_theme(const fs::path &root) {
  if (!fs::is_directory(root / "src") || !fs::is_directory(root / "include")) {
    throw std::runtime_error{"not the editor source directory: " +
                             root.string()};
  }
  // (file, literal) -> how many times it was found.
  std::map<std::pair<std::string, std::string>, std::size_t> seen;
  std::vector<std::string> unexpected;
  std::size_t files = 0U;
  for (const char *top : {"src", "include"}) {
    for (const fs::directory_entry &entry :
         fs::recursive_directory_iterator{root / top}) {
      if (!entry.is_regular_file() || !scanned(entry.path())) {
        continue;
      }
      ++files;
      const std::string relative =
          fs::relative(entry.path(), root).generic_string();
      for (const Found &colour : numeric_colours(read_file(entry.path()))) {
        const std::size_t count = ++seen[{relative, colour.literal}];
        std::size_t limit = 0U;
        for (const Allowed &allow : allowed) {
          if (allow.file == relative && allow.literal == colour.literal) {
            limit = allow.count;
          }
        }
        if (count > limit) {
          unexpected.push_back(relative + ":" + std::to_string(colour.line) +
                               ": " + colour.literal);
        }
      }
    }
  }
  if (files < 50U) {
    throw std::runtime_error{"scanned only " + std::to_string(files) +
                             " files under " + root.string()};
  }
  std::ostringstream problems;
  for (const std::string &where : unexpected) {
    problems << "  inline colour (use a gui::Theme entry): " << where << "\n";
  }
  for (const Allowed &allow : allowed) {
    const auto found =
        seen.find({std::string{allow.file}, std::string{allow.literal}});
    const std::size_t count = found == seen.end() ? 0U : found->second;
    if (count < allow.count) {
      problems << "  stale allowance (found " << count << " of "
               << allow.count << "): " << allow.file << ": " << allow.literal
               << "\n";
    }
  }
  if (!problems.str().empty()) {
    throw std::runtime_error{"\n" + problems.str()};
  }
}

} // namespace

int main(int argc, char **argv) {
  try {
    if (argc < 2) {
      throw std::runtime_error{"usage: inline_colour_guard <engine/editor dir>"};
    }
    scanner_finds_numeric_colours_only();
    editor_sources_take_colours_from_the_theme(fs::path{argv[1]});
  } catch (const std::exception &error) {
    std::cerr << "[fail] " << error.what() << "\n";
    return 1;
  }
  std::cout << "[pass] editor inline colour guard\n";
  return 0;
}
