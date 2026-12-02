/**
 * @file        kernel/xam/xam_ui.h
 * @brief       App-drawn replacements for the system dialogs a title asks for
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include <rex/types.h>

struct ImGuiIO;

namespace rex::kernel::xam {

// The title's text entry request (XamShowKeyboardUI), as UTF-8.
struct KeyboardUIRequest {
  std::string title;
  std::string description;
  std::string default_text;
  // UTF-16 code units the result may hold: the title's buffer less its terminator.
  uint32_t max_length = 0;
  uint32_t flags = 0;  // the title's VKBD_* flags, as passed
};

// The title's message box request (XamShowMessageBoxUI), as UTF-8.
struct MessageBoxUIRequest {
  std::string title;
  std::string text;
  std::vector<std::string> buttons;
  uint32_t active_button = 0;
  uint32_t flags = 0;  // the title's XMB_* flags, as passed
};

// An app's drawing of a text entry. Draw runs on the UI thread inside the dialog's ImGui frame,
// once a frame, until it returns true with the result: `text`, or `cancelled` set.
class KeyboardUI {
 public:
  virtual ~KeyboardUI() = default;
  virtual bool Draw(ImGuiIO& io, std::string& text, bool& cancelled) = 0;
};

// An app's drawing of a message box: as KeyboardUI, finishing with the chosen button's index.
class MessageBoxUI {
 public:
  virtual ~MessageBoxUI() = default;
  virtual bool Draw(ImGuiIO& io, uint32_t& button) = 0;
};

using KeyboardUIFactory = std::function<std::unique_ptr<KeyboardUI>(const KeyboardUIRequest&)>;
using MessageBoxUIFactory =
    std::function<std::unique_ptr<MessageBoxUI>(const MessageBoxUIRequest&)>;

// Replace the drawing of XamShowKeyboardUI / XamShowMessageBoxUI (set before the title runs).
// The factory is asked on each call, on the title's thread; returning null keeps the SDK's own
// dialog for that call. The title gets the result exactly as from the SDK's dialog: the same
// overlapped completion, buffer format and cancel result.
void SetKeyboardUIFactory(KeyboardUIFactory factory);
void SetMessageBoxUIFactory(MessageBoxUIFactory factory);

// The exports themselves, for host tests that drive them from a kernel thread (an XHostThread)
// with guest memory, as a title would.
u32 XamShowKeyboardUI_entry(u32 user_index, u32 flags, mapped_wstring default_text,
                            mapped_wstring title, mapped_wstring description, mapped_wstring buffer,
                            u32 buffer_length, mapped_void overlapped);
u32 XamShowMessageBoxUI_entry(u32 user_index, mapped_wstring title_ptr, mapped_wstring text_ptr,
                              u32 button_count, mapped_u32 button_ptrs, u32 active_button,
                              u32 flags, mapped_u32 result_ptr, mapped_void overlapped);

}  // namespace rex::kernel::xam
