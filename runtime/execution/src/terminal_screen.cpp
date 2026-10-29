#include "naim/execution/terminal_screen.h"

#include <algorithm>
#include <deque>
#include <stdexcept>
#include <utility>
#include <vterm.h>

namespace naim::execution {
namespace {
void check_size(int rows, int columns) {
  if (rows < 1 || columns < 1 || rows > 1000 || columns > 1000)
    throw std::invalid_argument(
        "Terminal size must be between 1 and 1000 cells per axis");
}
VTermModifier modifier(int value) {
  if ((value & ~7) != 0)
    throw std::invalid_argument("Invalid terminal key modifiers");
  return static_cast<VTermModifier>(value);
}
VTermKey key_code(TerminalKey key) {
  switch (key) {
  case TerminalKey::Enter:
    return VTERM_KEY_ENTER;
  case TerminalKey::Tab:
    return VTERM_KEY_TAB;
  case TerminalKey::Backspace:
    return VTERM_KEY_BACKSPACE;
  case TerminalKey::Escape:
    return VTERM_KEY_ESCAPE;
  case TerminalKey::Up:
    return VTERM_KEY_UP;
  case TerminalKey::Down:
    return VTERM_KEY_DOWN;
  case TerminalKey::Left:
    return VTERM_KEY_LEFT;
  case TerminalKey::Right:
    return VTERM_KEY_RIGHT;
  case TerminalKey::Insert:
    return VTERM_KEY_INS;
  case TerminalKey::Delete:
    return VTERM_KEY_DEL;
  case TerminalKey::Home:
    return VTERM_KEY_HOME;
  case TerminalKey::End:
    return VTERM_KEY_END;
  case TerminalKey::PageUp:
    return VTERM_KEY_PAGEUP;
  case TerminalKey::PageDown:
    return VTERM_KEY_PAGEDOWN;
  default:
    const auto function =
        static_cast<int>(key) - static_cast<int>(TerminalKey::F1);
    if (function < 0 || function >= 12)
      throw std::invalid_argument("Unknown terminal key");
    return static_cast<VTermKey>(VTERM_KEY_FUNCTION(function + 1));
  }
}
} // namespace

class TerminalScreen::Impl final {
public:
  Impl(int rows, int columns) {
    check_size(rows, columns);
    terminal_ = vterm_new(rows, columns);
    if (!terminal_)
      throw std::bad_alloc();
    vterm_set_utf8(terminal_, 1);
    state_ = vterm_obtain_state(terminal_);
    screen_ = vterm_obtain_screen(terminal_);
    vterm_screen_enable_altscreen(screen_, 1);
    vterm_screen_enable_reflow(screen_, true);
    VTermColor foreground, background;
    vterm_color_rgb(&foreground, 238, 246, 255);
    vterm_color_rgb(&background, 2, 11, 23);
    vterm_state_set_default_colors(state_, &foreground, &background);
    static const VTermScreenCallbacks callbacks{
        .damage = nullptr,
        .moverect = nullptr,
        .movecursor =
            [](VTermPos, VTermPos, int visible, void *user) {
              static_cast<Impl *>(user)->cursor_visible_ = visible;
              return 1;
            },
        .settermprop =
            [](VTermProp property, VTermValue *value, void *user) {
              auto &self = *static_cast<Impl *>(user);
              if (property == VTERM_PROP_ALTSCREEN)
                self.alternate_ = value->boolean;
              if (property == VTERM_PROP_CURSORVISIBLE)
                self.cursor_visible_ = value->boolean;
              if (property == VTERM_PROP_MOUSE)
                self.mouse_tracking_ = value->number != VTERM_PROP_MOUSE_NONE;
              return 1;
            },
        .bell = nullptr,
        .resize = nullptr,
        .sb_pushline =
            [](int count, const VTermScreenCell *cells, void *user) {
              auto &self = *static_cast<Impl *>(user);
              self.history_.emplace_back(cells, cells + count);
              if (self.history_.size() > kHistoryLines)
                self.history_.pop_front();
              return 1;
            },
        .sb_popline =
            [](int count, VTermScreenCell *cells, void *user) {
              auto &self = *static_cast<Impl *>(user);
              if (self.history_.empty())
                return 0;
              auto line = std::move(self.history_.back());
              self.history_.pop_back();
              std::fill_n(cells, count, VTermScreenCell{});
              std::copy_n(line.begin(),
                          std::min<std::size_t>(line.size(), count), cells);
              return 1;
            },
        .sb_clear =
            [](void *user) {
              static_cast<Impl *>(user)->history_.clear();
              return 1;
            }};
    vterm_screen_set_callbacks(screen_, &callbacks, this);
    vterm_output_set_callback(
        terminal_,
        [](const char *bytes, std::size_t count, void *user) {
          static_cast<Impl *>(user)->output_.append(bytes, count);
        },
        this);
    // No clipboard selection callbacks: OSC 52 must not read or write the
    // system clipboard. Process output is not user authorization.
    vterm_screen_reset(screen_, 1);
  }
  ~Impl() { vterm_free(terminal_); }

  TerminalCell Cell(VTermScreenCell cell) const {
    TerminalCell result;
    for (const auto codepoint : cell.chars) {
      if (!codepoint)
        break;
      // libvterm marks the continuation of a wide glyph with UINT32_MAX.
      if (codepoint != UINT32_MAX)
        result.text.push_back(static_cast<char32_t>(codepoint));
    }
    vterm_screen_convert_color_to_rgb(screen_, &cell.fg);
    vterm_screen_convert_color_to_rgb(screen_, &cell.bg);
    result.foreground = {cell.fg.rgb.red, cell.fg.rgb.green, cell.fg.rgb.blue};
    result.background = {cell.bg.rgb.red, cell.bg.rgb.green, cell.bg.rgb.blue};
    if (cell.attrs.reverse)
      std::swap(result.foreground, result.background);
    result.width = cell.chars[0] == UINT32_MAX ? 0 : cell.width;
    result.bold = cell.attrs.bold;
    result.italic = cell.attrs.italic;
    result.underline = cell.attrs.underline != 0;
    result.strike = cell.attrs.strike;
    result.conceal = cell.attrs.conceal;
    return result;
  }

  static constexpr std::size_t kHistoryLines = 2000;
  VTerm *terminal_ = nullptr;
  VTermState *state_ = nullptr;
  VTermScreen *screen_ = nullptr;
  bool cursor_visible_ = true;
  bool alternate_ = false;
  bool mouse_tracking_ = false;
  std::deque<std::vector<VTermScreenCell>> history_;
  std::string output_;
};

TerminalScreen::TerminalScreen(int rows, int columns)
    : impl_(std::make_unique<Impl>(rows, columns)) {}
TerminalScreen::~TerminalScreen() = default;
void TerminalScreen::Feed(std::string_view bytes) {
  while (!bytes.empty()) {
    const auto count =
        vterm_input_write(impl_->terminal_, bytes.data(), bytes.size());
    if (count == 0)
      throw std::runtime_error("Terminal parser made no progress");
    bytes.remove_prefix(count);
  }
  vterm_screen_flush_damage(impl_->screen_);
}
void TerminalScreen::Resize(int rows, int columns) {
  check_size(rows, columns);
  vterm_set_size(impl_->terminal_, rows, columns);
  vterm_screen_flush_damage(impl_->screen_);
}
void TerminalScreen::Reset() {
  impl_->history_.clear();
  impl_->output_.clear();
  vterm_screen_reset(impl_->screen_, 1);
}
TerminalFrame TerminalScreen::Frame() const {
  TerminalFrame frame;
  vterm_get_size(impl_->terminal_, &frame.rows, &frame.columns);
  VTermPos cursor;
  vterm_state_get_cursorpos(impl_->state_, &cursor);
  frame.cursor_row = cursor.row;
  frame.cursor_column = cursor.col;
  frame.cursor_visible = impl_->cursor_visible_;
  frame.alternate_screen = impl_->alternate_;
  frame.mouse_tracking = impl_->mouse_tracking_;
  frame.cells.reserve(static_cast<std::size_t>(frame.rows * frame.columns));
  for (int row = 0; row < frame.rows; ++row)
    for (int column = 0; column < frame.columns; ++column) {
      VTermScreenCell cell{};
      vterm_screen_get_cell(impl_->screen_, {row, column}, &cell);
      frame.cells.push_back(impl_->Cell(cell));
    }
  return frame;
}
std::string TerminalScreen::TakeOutput() {
  return std::exchange(impl_->output_, {});
}
void TerminalScreen::Key(TerminalKey key, int modifiers) {
  vterm_keyboard_key(impl_->terminal_, key_code(key), modifier(modifiers));
}
void TerminalScreen::Text(char32_t character, int modifiers) {
  if (character > 0x10ffff || (character >= 0xd800 && character <= 0xdfff))
    throw std::invalid_argument("Invalid Unicode scalar value");
  vterm_keyboard_unichar(impl_->terminal_, character, modifier(modifiers));
}
void TerminalScreen::Paste(std::u32string_view text) {
  // Validate before emitting a partial paste sequence.
  for (const auto character : text)
    if (character > 0x10ffff || (character >= 0xd800 && character <= 0xdfff))
      throw std::invalid_argument("Invalid Unicode scalar value in paste");
  vterm_keyboard_start_paste(impl_->terminal_);
  for (const auto character : text)
    vterm_keyboard_unichar(impl_->terminal_, character, VTERM_MOD_NONE);
  vterm_keyboard_end_paste(impl_->terminal_);
}
void TerminalScreen::MouseMove(int row, int column, int modifiers) {
  int rows, columns;
  vterm_get_size(impl_->terminal_, &rows, &columns);
  if (row < 0 || column < 0 || row >= rows || column >= columns)
    throw std::invalid_argument("Mouse position is outside terminal");
  vterm_mouse_move(impl_->terminal_, row, column, modifier(modifiers));
}
void TerminalScreen::MouseButton(int button, bool pressed, int modifiers) {
  if (button < 1 || button > 5)
    throw std::invalid_argument("Invalid terminal mouse button");
  vterm_mouse_button(impl_->terminal_, button, pressed, modifier(modifiers));
}
void TerminalScreen::Focus(bool focused) {
  if (focused)
    vterm_state_focus_in(impl_->state_);
  else
    vterm_state_focus_out(impl_->state_);
}
std::size_t TerminalScreen::HistorySize() const {
  return impl_->history_.size();
}
std::vector<TerminalCell> TerminalScreen::HistoryLine(std::size_t index) const {
  if (index >= impl_->history_.size())
    throw std::out_of_range("Terminal history line is unavailable");
  std::vector<TerminalCell> result;
  for (const auto &cell : impl_->history_[index])
    result.push_back(impl_->Cell(cell));
  return result;
}
} // namespace naim::execution
