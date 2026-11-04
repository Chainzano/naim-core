#include "naim/execution/terminal_input.h"
#include <algorithm>
#include <array>
#include <stdexcept>

namespace naim::execution {
namespace {
constexpr auto keys = std::to_array<std::string_view>(
    {"enter", "tab",    "backspace", "escape", "up",  "down",    "left",
     "right", "insert", "delete",    "home",   "end", "page_up", "page_down",
     "f1",    "f2",     "f3",        "f4",     "f5",  "f6",      "f7",
     "f8",    "f9",     "f10",       "f11",    "f12"});
static_assert(keys.size() == static_cast<unsigned>(TerminalKey::F12) + 1);
int number(const Json &value, const char *field, int maximum) {
  const auto &item = value.at(field);
  if (!item.is_number_integer() ||
      (!item.is_number_unsigned() && item.get<std::int64_t>() < 0) ||
      item.get<std::uint64_t>() > static_cast<unsigned>(maximum))
    throw std::invalid_argument(std::string("Invalid terminal input field: ") +
                                field);
  return item.get<int>();
}
void fields(const Json &value, std::initializer_list<std::string_view> names) {
  for (const auto &item : value.items())
    if (std::find(names.begin(), names.end(), item.key()) == names.end())
      throw std::invalid_argument("Unexpected terminal input field: " +
                                  item.key());
}
} // namespace
Json terminal_input_json(const TerminalInput &input) {
  Json result;
  switch (input.kind) {
  case TerminalInput::Kind::Key:
    if (static_cast<unsigned>(input.key) >= keys.size())
      throw std::invalid_argument("Invalid terminal input key");
    result = {{"type", "key"},
              {"key", keys[static_cast<unsigned>(input.key)]},
              {"modifiers", input.modifiers}};
    break;
  case TerminalInput::Kind::Text:
  case TerminalInput::Kind::Paste:
    result = {
        {"type", input.kind == TerminalInput::Kind::Text ? "text" : "paste"},
        {"codepoints",
         std::vector<std::uint32_t>(input.text.begin(), input.text.end())}};
    if (input.kind == TerminalInput::Kind::Text)
      result["modifiers"] = input.modifiers;
    break;
  case TerminalInput::Kind::MouseMove:
    result = {{"type", "mouse_move"},
              {"row", input.row},
              {"column", input.column},
              {"modifiers", input.modifiers}};
    break;
  case TerminalInput::Kind::MouseButton:
    result = {{"type", "mouse_button"},
              {"button", input.button},
              {"pressed", input.pressed},
              {"modifiers", input.modifiers}};
    break;
  case TerminalInput::Kind::Focus:
    result = {{"type", "focus"}, {"focused", input.focused}};
    break;
  default:
    throw std::invalid_argument("Invalid terminal input type");
  }
  return result;
}
TerminalInput parse_terminal_input(const Json &value) {
  if (!value.is_object())
    throw std::invalid_argument("Terminal input needs an object");
  const auto type = value.at("type").get<std::string>();
  TerminalInput result;
  if (type == "key") {
    fields(value, {"type", "key", "modifiers"});
    result.kind = TerminalInput::Kind::Key;
    const auto key = value.at("key").get<std::string>();
    const auto found = std::find(keys.begin(), keys.end(), key);
    if (found == keys.end())
      throw std::invalid_argument("Unknown terminal key");
    result.key = static_cast<TerminalKey>(found - keys.begin());
  } else if (type == "text" || type == "paste") {
    if (type == "text")
      fields(value, {"type", "codepoints", "modifiers"});
    else
      fields(value, {"type", "codepoints"});
    result.kind =
        type == "text" ? TerminalInput::Kind::Text : TerminalInput::Kind::Paste;
    const auto &points = value.at("codepoints");
    if (!points.is_array())
      throw std::invalid_argument("Terminal text needs Unicode scalars");
    for (const auto &point : points) {
      if (!point.is_number_integer() ||
          (!point.is_number_unsigned() && point.get<std::int64_t>() < 0) ||
          point.get<std::uint64_t>() > 0x10ffff)
        throw std::invalid_argument("Invalid terminal Unicode scalar");
      const auto scalar = point.get<std::uint32_t>();
      if (scalar >= 0xd800 && scalar <= 0xdfff)
        throw std::invalid_argument("Invalid terminal Unicode surrogate");
      result.text += static_cast<char32_t>(scalar);
    }
  } else if (type == "mouse_move") {
    fields(value, {"type", "row", "column", "modifiers"});
    result.kind = TerminalInput::Kind::MouseMove;
    result.row = number(value, "row", 999);
    result.column = number(value, "column", 999);
  } else if (type == "mouse_button") {
    fields(value, {"type", "button", "pressed", "modifiers"});
    result.kind = TerminalInput::Kind::MouseButton;
    result.button = number(value, "button", 5);
    if (!result.button)
      throw std::invalid_argument("Invalid terminal mouse button");
    result.pressed = value.at("pressed").get<bool>();
  } else if (type == "focus") {
    fields(value, {"type", "focused"});
    result.kind = TerminalInput::Kind::Focus;
    result.focused = value.at("focused").get<bool>();
  } else
    throw std::invalid_argument("Unknown terminal input type");
  if (result.kind != TerminalInput::Kind::Paste &&
      result.kind != TerminalInput::Kind::Focus)
    result.modifiers = number(value, "modifiers", 7);
  return result;
}
std::string encode_terminal_input(TerminalScreen &screen,
                                  const TerminalInput &input) {
  // This also validates native callers before modifying parser input state.
  const auto checked = parse_terminal_input(terminal_input_json(input));
  switch (checked.kind) {
  case TerminalInput::Kind::Key:
    screen.Key(checked.key, checked.modifiers);
    break;
  case TerminalInput::Kind::Text:
    for (const auto point : checked.text)
      screen.Text(point, checked.modifiers);
    break;
  case TerminalInput::Kind::Paste:
    screen.Paste(checked.text);
    break;
  case TerminalInput::Kind::MouseMove:
    screen.MouseMove(checked.row, checked.column, checked.modifiers);
    break;
  case TerminalInput::Kind::MouseButton:
    screen.MouseButton(checked.button, checked.pressed, checked.modifiers);
    break;
  case TerminalInput::Kind::Focus:
    screen.Focus(checked.focused);
    break;
  }
  return screen.TakeOutput();
}
} // namespace naim::execution
