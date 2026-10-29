#pragma once
#include "naim/execution/json.h"
#include "naim/execution/terminal_screen.h"

namespace naim::execution {
// Meaningful input is encoded by the retained owner parser. A reconnecting
// view does not have to reconstruct application-cursor, paste or mouse modes.
struct TerminalInput {
  enum class Kind { Key, Text, Paste, MouseMove, MouseButton, Focus };
  Kind kind = Kind::Text;
  TerminalKey key = TerminalKey::Enter;
  std::u32string text;
  int modifiers = 0, row = 0, column = 0, button = 1;
  bool pressed = false, focused = false;
};
Json terminal_input_json(const TerminalInput &input);
TerminalInput parse_terminal_input(const Json &value);
// Call with the parser owner lock held. Validation precedes encoded input.
std::string encode_terminal_input(TerminalScreen &screen,
                                  const TerminalInput &input);
} // namespace naim::execution
