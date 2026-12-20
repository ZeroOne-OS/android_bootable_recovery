/*
 * Copyright (C) 2011 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "recovery_ui/screen_ui.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <aidl/android/hardware/health/BatteryStatus.h>

#include <android-base/chrono_utils.h>
#include <android-base/logging.h>
#include <android-base/properties.h>
#include <android-base/stringprintf.h>
#include <android-base/strings.h>

#include <health/utils.h>
#include <healthd/BatteryMonitor.h>

#include "minui/minui.h"
#include "otautil/paths.h"
#include "recovery_ui/device.h"
#include "recovery_ui/ui.h"

enum DirectRenderManager {
    DRM_INNER,
    DRM_OUTER,
};

// Return the current time as a double (including fractions of a second).
static double now() {
  struct timeval tv;
  gettimeofday(&tv, nullptr);
  return tv.tv_sec + tv.tv_usec / 1000000.0;
}

Menu::Menu(size_t initial_selection, const DrawInterface& draw_func)
    : selection_(initial_selection), draw_funcs_(draw_func) {}

int Menu::selection() const {
  return selection_;
}

TextMenu::TextMenu(bool wrappable, size_t max_length,
                   const std::vector<std::string>& headers, const std::vector<std::string>& items,
                   size_t initial_selection, int char_height, const DrawInterface& draw_funcs)
    : Menu(initial_selection, draw_funcs),
      wrappable_(wrappable),
      calibrated_height_(false),
      max_display_items_(items.size()),
      max_item_length_(max_length),
      text_headers_(headers),
      menu_start_(0),
      char_height_(char_height) {

  size_t items_count = items.size();
  for (size_t i = 0; i < items_count; ++i) {
    text_items_.emplace_back(items[i].substr(0, max_item_length_));
  }

  CHECK(!text_items_.empty());
}

const std::vector<std::string>& TextMenu::text_headers() const {
  return text_headers_;
}

std::string TextMenu::TextItem(size_t index) const {
  CHECK_LT(index, text_items_.size());

  return text_items_[index];
}

size_t TextMenu::MenuStart() const {
  return menu_start_;
}

size_t TextMenu::MenuEnd() const {
  return std::min(ItemsCount(), menu_start_ + max_display_items_);
}

size_t TextMenu::ItemsCount() const {
  return text_items_.size();
}

bool TextMenu::ItemsOverflow(std::string* cur_selection_str) const {
  if (ItemsCount() <= max_display_items_) {
    return false;
  }

  *cur_selection_str =
      android::base::StringPrintf("Current item: %d/%zu", selection_ + 1, ItemsCount());
  return true;
}

// TODO(xunchang) modify the function parameters to button up & down.
int TextMenu::Select(int sel) {
  CHECK_LE(ItemsCount(), static_cast<size_t>(std::numeric_limits<int>::max()));
  int count = ItemsCount();

  int min = IsMain() ? 0 : -1; // -1 is back arrow

  if (sel < min) {
    selection_ = wrappable() ? count - 1 : min;
  } else if (sel >= count) {
    selection_ = wrappable() ? min : count - 1;
  } else {
    selection_ = sel;
  }

  if (selection_ >= 0) {
    if (selection_ < menu_start_) {
      menu_start_ = selection_;
    } else if (static_cast<size_t>(selection_) >= MenuEnd()) {
      menu_start_ = selection_ - max_display_items_ + 1;
    }
  }

  return selection_;
}

int TextMenu::SelectVisible(int relative_sel) {
  int sel = relative_sel;
  if (menu_start_ > 0) {
    sel += menu_start_;
  }

  return Select(sel);
}

int TextMenu::Scroll(int updown) {
  if ((updown > 0 && menu_start_ + max_display_items_ < ItemsCount()) ||
      (updown < 0 && menu_start_ > 0)) {
    menu_start_ += updown;

    /* We can receive a kInvokeItem event from a different source than touch,
       like from Power button. For this reason, selection should not get out of
       the screen. Constrain it to the first or last visible item of the list */
    if (selection_ < menu_start_) {
      selection_ = menu_start_;
    } else if (selection_ >= menu_start_ + max_display_items_) {
      selection_ = menu_start_ + max_display_items_ - 1;
    }
  }
  return selection_;
}

int TextMenu::DrawHeader(int x, int y) const {
  int offset = 0;

  draw_funcs_.SetColor(UIElement::HEADER);
  offset += draw_funcs_.DrawWrappedTextLines(x, y + offset, text_headers());

  return offset;
}

int TextMenu::DrawItems(int x, int y, int screen_width, bool long_press) const {
  int offset = 0;
  int padding = draw_funcs_.MenuItemPadding();

  // Lead-in matches the old horizontal rule so touch hit-testing stays aligned.
  offset += 12;

  int item_container_offset = offset; // store it for drawing scrollbar on most top

  const int bar_x = padding;
  const int bar_width = std::max(0, screen_width - padding * 2);
  const int text_x = std::max(x, bar_x + padding / 2);
  // Bar, row step, and scrollbar share this height. It matches MenuItemHeight().
  const int item_height = padding + char_height_ + padding;

  const size_t start = MenuStart();
  const size_t end = MenuEnd();
  const int card_gap = std::max(2, padding / 7);
  for (size_t i = start; i < end; ++i) {
    const bool selected = i == static_cast<size_t>(selection());
    const bool is_first = (i == start);
    const bool is_last = (i + 1 == end);
    if (!draw_funcs_.DrawStyledMenuItem(bar_x, y + offset, bar_width, item_height, TextItem(i),
                                        selected, long_press, is_first, is_last)) {
      draw_funcs_.SetColor(selected ? (long_press ? UIElement::MENU_SEL_BG_ACTIVE
                                                  : UIElement::MENU_SEL_BG)
                                    : UIElement::MENU_BG);

      // Fallback pill cards for non-ZeroOne UI subclasses (Wear/VR/tests).
      draw_funcs_.DrawHighlightBar(bar_x, y + offset + card_gap, bar_width,
                                   std::max(1, item_height - card_gap * 2),
                                   true /* round_top */, true /* round_bottom */);

      draw_funcs_.SetColor(selected ? UIElement::MENU_SEL_FG : UIElement::MENU);
      draw_funcs_.DrawTextLine(text_x, y + offset, TextItem(i), selected /* bold */);
    }
    offset += item_height;
  }

  std::string unused;
  if (ItemsOverflow(&unused)) {
    const int visible = static_cast<int>(max_display_items_);
    const int container_height = visible * item_height;
    const int steps = static_cast<int>(ItemsCount() - max_display_items_) + 1;
    const int bar_height = std::max(1, container_height / steps);
    const int start_y = y + item_container_offset + bar_height * static_cast<int>(menu_start_);
    draw_funcs_.SetColor(UIElement::SCROLLBAR);
    draw_funcs_.DrawScrollBar(start_y, bar_height);
  }

  return offset;
}

GraphicMenu::GraphicMenu(const GRSurface* graphic_headers,
                         const std::vector<const GRSurface*>& graphic_items,
                         size_t initial_selection, const DrawInterface& draw_funcs)
    : Menu(initial_selection, draw_funcs) {
  graphic_headers_ = graphic_headers->Clone();
  graphic_items_.reserve(graphic_items.size());
  for (const auto& item : graphic_items) {
    graphic_items_.emplace_back(item->Clone());
  }
}

// Define destructor out-of-line so that GRSurface is defined for unique_ptr.
GraphicMenu::~GraphicMenu() = default;

int GraphicMenu::Select(int sel) {
  CHECK_LE(graphic_items_.size(), static_cast<size_t>(std::numeric_limits<int>::max()));
  int count = graphic_items_.size();

  // Wraps the selection at boundary if the menu is not scrollable.
  if (sel < 0) {
    selection_ = count - 1;
  } else if (sel >= count) {
    selection_ = 0;
  } else {
    selection_ = sel;
  }

  return selection_;
}

int GraphicMenu::DrawHeader(int x, int y) const {
  draw_funcs_.SetColor(UIElement::HEADER);
  draw_funcs_.DrawTextIcon(x, y, graphic_headers_.get());
  return graphic_headers_->height;
}

int GraphicMenu::DrawItems(int x, int y, int screen_width, bool long_press) const {
  int offset = 0;
  int padding = draw_funcs_.MenuItemPadding();

  offset += 12;

  const int bar_x = padding;
  const int bar_width = std::max(0, screen_width - padding * 2);
  const int text_x = std::max(x, bar_x + padding / 2);
  const size_t count = graphic_items_.size();

  for (size_t i = 0; i < count; i++) {
    auto& item = graphic_items_[i];
    const bool selected = i == static_cast<size_t>(selection_);
    draw_funcs_.SetColor(selected ? (long_press ? UIElement::MENU_SEL_BG_ACTIVE
                                                : UIElement::MENU_SEL_BG)
                                  : UIElement::MENU_BG);

    draw_funcs_.DrawHighlightBar(bar_x, y + offset, bar_width, item->height, i == 0,
                                 i + 1 == count);

    draw_funcs_.SetColor(selected ? UIElement::MENU_SEL_FG : UIElement::MENU);
    draw_funcs_.DrawTextIcon(text_x, y + offset, item.get());
    offset += item->height;
  }

  return offset;
}

size_t GraphicMenu::ItemsCount() const {
  return graphic_items_.size();
}

bool GraphicMenu::Validate(size_t max_width, size_t max_height, const GRSurface* graphic_headers,
                           const std::vector<const GRSurface*>& graphic_items) {
  int offset = 0;
  if (!ValidateGraphicSurface(max_width, max_height, offset, graphic_headers)) {
    return false;
  }
  offset += graphic_headers->height;

  for (const auto& item : graphic_items) {
    if (!ValidateGraphicSurface(max_width, max_height, offset, item)) {
      return false;
    }
    offset += item->height;
  }

  return true;
}

bool GraphicMenu::ValidateGraphicSurface(size_t max_width, size_t max_height, int y,
                                         const GRSurface* surface) {
  if (!surface) {
    fprintf(stderr, "Graphic surface can not be null\n");
    return false;
  }

  if (surface->pixel_bytes != 1 || surface->width != surface->row_bytes) {
    fprintf(stderr, "Invalid graphic surface, pixel bytes: %zu, width: %zu row_bytes: %zu\n",
            surface->pixel_bytes, surface->width, surface->row_bytes);
    return false;
  }

  if (surface->width > max_width || surface->height > max_height - y) {
    fprintf(stderr,
            "Graphic surface doesn't fit into the screen. width: %zu, height: %zu, max_width: %zu,"
            " max_height: %zu, vertical offset: %d\n",
            surface->width, surface->height, max_width, max_height, y);
    return false;
  }

  return true;
}

MenuDrawFunctions::MenuDrawFunctions(const DrawInterface& wrappee)
    : wrappee_(wrappee) {
}

int MenuDrawFunctions::DrawTextLine(int x, int y, const std::string& line, bool bold) const {
  gr_text(gr_menu_font(), x, y + MenuItemPadding(), line.c_str(), bold);
  return 2 * MenuItemPadding() + MenuCharHeight();
}

int MenuDrawFunctions::DrawTextLines(int x, int y, const std::vector<std::string>& lines) const {
  int offset = 0;
  for (const auto& line : lines) {
    offset += DrawTextLine(x, y + offset, line, false);
  }
  return offset;
}

int MenuDrawFunctions::DrawWrappedTextLines(int x, int y, const std::vector<std::string>& lines) const {
  const int padding = MenuItemPadding() / 2;

  // Keep symmetrical margins based on the given offset (i.e. x).
  size_t text_cols = (gr_fb_width() - x * 2) / MenuCharWidth();
  int offset = 0;
  for (const auto& line : lines) {
    size_t next_start = 0;
    while (next_start < line.size()) {
      std::string sub = line.substr(next_start, text_cols + 1);
      if (sub.size() <= text_cols) {
        next_start += sub.size();
      } else {
        // Line too long and must be wrapped to text_cols columns.
        size_t last_space = sub.find_last_of(" \t\n");
        if (last_space == std::string::npos) {
          // No space found, just draw as much as we can.
          sub.resize(text_cols);
          next_start += text_cols;
        } else {
          sub.resize(last_space);
          next_start += last_space + 1;
        }
      }
      offset += DrawTextLine(x, y + offset, sub, false) - (2 * MenuItemPadding() - padding);
    }
  }
  if (!lines.empty()) {
    offset += 2 * MenuItemPadding() - padding;
  }
  return offset;
}

constexpr int kDefaultMarginHeight = 0;
constexpr int kDefaultMarginWidth = 0;
constexpr int kDefaultAnimationFps = 30;

ScreenRecoveryUI::ScreenRecoveryUI()
    : margin_width_(
          android::base::GetIntProperty("ro.recovery.ui.margin_width", kDefaultMarginWidth)),
      margin_height_(
          android::base::GetIntProperty("ro.recovery.ui.margin_height", kDefaultMarginHeight)),
      animation_fps_(
          android::base::GetIntProperty("ro.recovery.ui.animation_fps", kDefaultAnimationFps)),
      density_(static_cast<float>(android::base::GetIntProperty("ro.sf.lcd_density", 160)) / 160.f),
      blank_unblank_on_init_(
          android::base::GetBoolProperty("ro.recovery.ui.blank_unblank_on_init", false)),
      current_icon_(NONE),
      current_frame_(0),
      intro_done_(false),
      progressBarType(EMPTY),
      progressScopeStart(0),
      progressScopeSize(0),
      progress(0),
      pagesIdentical(false),
      text_cols_(0),
      text_rows_(0),
      text_(nullptr),
      text_col_(0),
      text_row_(0),
      show_text(false),
      show_text_ever(false),
      file_viewer_text_(nullptr),
      stage(-1),
      max_stage(-1),
      locale_(""),
      rtl_locale_(false),
      batt_capacity_(-1),
      charging_(false),
      is_graphics_available(false) {}

ScreenRecoveryUI::~ScreenRecoveryUI() {
  batt_monitor_thread_stopped_ = true;
  if (batt_monitor_thread_.joinable()) {
    batt_monitor_thread_.join();
  }

  progress_thread_stopped_ = true;
  if (progress_thread_.joinable()) {
    progress_thread_.join();
  }
  // No-op if gr_init() (via Init()) was not called or had failed.
  gr_exit();
}

const GRSurface* ScreenRecoveryUI::GetCurrentFrame() const {
  if (current_icon_ == INSTALLING_UPDATE || current_icon_ == ERASING) {
    return intro_done_ ? loop_frames_[current_frame_].get() : intro_frames_[current_frame_].get();
  }
  return error_icon_.get();
}

const GRSurface* ScreenRecoveryUI::GetCurrentText() const {
  switch (current_icon_) {
    case ERASING:
      return erasing_text_.get();
    case ERROR:
      return error_text_.get();
    case INSTALLING_UPDATE:
      return installing_text_.get();
    case NO_COMMAND:
      return no_command_text_.get();
    case NONE:
      abort();
  }
}

int ScreenRecoveryUI::PixelsFromDp(int dp) const {
  return dp * density_;
}

// Here's the intended layout:

//          | portrait    large        landscape      large
// ---------+-------------------------------------------------
//      gap |
// icon     |                   (200dp)
//      gap |    68dp      68dp             56dp      112dp
// text     |                    (14sp)
//      gap |    32dp      32dp             26dp       52dp
// progress |                     (2dp)
//      gap |

// Note that "baseline" is actually the *top* of each icon (because that's how our drawing routines
// work), so that's the more useful measurement for calling code. We use even top and bottom gaps.

enum Layout { PORTRAIT = 0, PORTRAIT_LARGE = 1, LANDSCAPE = 2, LANDSCAPE_LARGE = 3, LAYOUT_MAX };
enum Dimension { TEXT = 0, ICON = 1, DIMENSION_MAX };
static constexpr int kLayouts[LAYOUT_MAX][DIMENSION_MAX] = {
  { 32, 68 },   // PORTRAIT
  { 32, 68 },   // PORTRAIT_LARGE
  { 26, 56 },   // LANDSCAPE
  { 52, 112 },  // LANDSCAPE_LARGE
};

int ScreenRecoveryUI::GetAnimationBaseline() const {
  return GetTextBaseline() - PixelsFromDp(kLayouts[layout_][ICON]) -
         gr_get_height(loop_frames_[0].get());
}

int ScreenRecoveryUI::GetTextBaseline() const {
  return GetProgressBaseline() - PixelsFromDp(kLayouts[layout_][TEXT]) -
         gr_get_height(installing_text_.get());
}

int ScreenRecoveryUI::GetProgressBaseline() const {
  int elements_sum = gr_get_height(loop_frames_[0].get()) + PixelsFromDp(kLayouts[layout_][ICON]) +
                     gr_get_height(installing_text_.get()) + PixelsFromDp(kLayouts[layout_][TEXT]) +
                     gr_get_height(progress_bar_fill_.get());
  int bottom_gap = (ScreenHeight() - elements_sum) / 2;
  return ScreenHeight() - bottom_gap - gr_get_height(progress_bar_fill_.get());
}

// Clear the screen and draw the currently selected background icon (if any).
// Should only be called with updateMutex locked.
void ScreenRecoveryUI::draw_background_locked() {
  pagesIdentical = false;
  const auto& t = ActiveTheme();
  SetRgba(t.bg);
  gr_clear();
  if (current_icon_ != NONE) {
    if (max_stage != -1) {
      int stage_height = gr_get_height(stage_marker_empty_.get());
      int stage_width = gr_get_width(stage_marker_empty_.get());
      int x = (ScreenWidth() - max_stage * gr_get_width(stage_marker_empty_.get())) / 2;
      int y = ScreenHeight() - stage_height - margin_height_;
      for (int i = 0; i < max_stage; ++i) {
        const auto& stage_surface = (i < stage) ? stage_marker_fill_ : stage_marker_empty_;
        DrawSurface(stage_surface.get(), 0, 0, stage_width, stage_height, x, y);
        x += stage_width;
      }
    }

    const auto& text_surface = GetCurrentText();
    if (text_surface != nullptr) {
      int text_x = (ScreenWidth() - gr_get_width(text_surface)) / 2;
      int text_y = GetTextBaseline();
      SetRgba(t.fg);
      DrawTextIcon(text_x, text_y, text_surface);
    }
  }
}

// Draws the animation and progress bar (if any) on the screen. Does not flip pages. Should only be
// called with updateMutex locked.
void ScreenRecoveryUI::draw_foreground_locked() {
  const auto& t = ActiveTheme();
  if (current_icon_ != NONE) {
    const auto& frame = GetCurrentFrame();
    if (frame != nullptr) {
      int frame_width = gr_get_width(frame);
      int frame_height = gr_get_height(frame);
      int frame_x = (ScreenWidth() - frame_width) / 2;
      int frame_y = GetAnimationBaseline();
      if (frame_x >= 0 && frame_y >= 0 && (frame_x + frame_width) < ScreenWidth() &&
          (frame_y + frame_height) < ScreenHeight()) {
        DrawSurface(frame, 0, 0, frame_width, frame_height, frame_x, frame_y);
      }
    }
  }

  if (progressBarType != EMPTY) {
    const int bar_w = std::min(ScreenWidth() - PixelsFromDp(64),
                               std::max(PixelsFromDp(220), ScreenWidth() * 3 / 4));
    const int bar_h = std::max(PixelsFromDp(8), 10);
    const int progress_x = (ScreenWidth() - bar_w) / 2;
    const int progress_y = GetProgressBaseline();
    const int radius = bar_h / 2;
    const int clear_h = bar_h + char_height_ + PixelsFromDp(20);

    // Erase behind the modern progress bar and percentage label.
    SetRgba(t.bg);
    DrawFill(progress_x - PixelsFromDp(8), progress_y - PixelsFromDp(4),
             progress_x + bar_w + PixelsFromDp(8), progress_y + clear_h);

    // Track pill
    SetRgba(t.surface2);
    DrawRoundedRectCorners(progress_x, progress_y, bar_w, bar_h, radius, radius);
    SetRgba(t.border);
    DrawRoundedBorder(progress_x, progress_y, bar_w, bar_h, radius, radius, 1);

    if (progressBarType == DETERMINATE) {
      float p = OverallProgressLocked();
      int pos = static_cast<int>(p * bar_w);

      if (pos > 0) {
        const int fill_w = std::max(bar_h, pos);
        const int clamped_w = std::min(fill_w, bar_w);
        const int fill_x = rtl_locale_ ? (progress_x + bar_w - clamped_w) : progress_x;
        SetRgba(t.accent);
        DrawRoundedRectCorners(fill_x, progress_y, clamped_w, bar_h, radius, radius);
      }

      std::string pct = android::base::StringPrintf("%d%%", static_cast<int>(p * 100.0f + 0.5f));
      const int pct_w = static_cast<int>(pct.size()) * char_width_;
      SetRgba(t.muted);
      gr_text(gr_sys_font(), (ScreenWidth() - pct_w) / 2, progress_y + bar_h + PixelsFromDp(10),
              pct.c_str(), true);
    }
  }
}

static constexpr const char* kZeroOneThemePath = "/cache/recovery/zeroone_theme";

static std::string TrimLeadingWhitespace(const std::string& s) {
  size_t pos = s.find_first_not_of(" \t");
  return (pos == std::string::npos) ? "" : s.substr(pos);
}

static std::string TruncateLabel(const std::string& s, int max_px, int char_w) {
  if (max_px <= 0 || char_w <= 0) return "";
  const size_t max_chars = static_cast<size_t>(std::max(1, max_px / char_w));
  if (s.size() <= max_chars) return s;
  if (max_chars <= 2) return s.substr(0, max_chars);
  return s.substr(0, max_chars - 2) + "..";
}

static bool ContainsCaseInsensitive(const std::string& haystack, const char* needle) {
  std::string h = haystack;
  std::string n = needle;
  std::transform(h.begin(), h.end(), h.begin(), [](unsigned char c) { return std::tolower(c); });
  std::transform(n.begin(), n.end(), n.begin(), [](unsigned char c) { return std::tolower(c); });
  return h.find(n) != std::string::npos;
}

// Breaks |s| into lines of at most |max_chars| characters, at spaces where possible.
static std::vector<std::string> WrapText(const std::string& s, size_t max_chars) {
  std::vector<std::string> lines;
  if (max_chars == 0) return lines;
  size_t start = 0;
  while (start < s.size()) {
    size_t remaining = s.size() - start;
    if (remaining <= max_chars) {
      lines.push_back(s.substr(start));
      break;
    }
    size_t cut = s.rfind(' ', start + max_chars);
    if (cut == std::string::npos || cut <= start) {
      cut = start + max_chars;
      lines.push_back(s.substr(start, cut - start));
      start = cut;
    } else {
      lines.push_back(s.substr(start, cut - start));
      start = cut + 1;
    }
  }
  if (lines.empty()) lines.emplace_back();
  return lines;
}

const ScreenRecoveryUI::ThemePalette& ScreenRecoveryUI::ActiveTheme() const {
  static const ThemePalette kDarkTheme{
      .bg = { 0x07, 0x09, 0x0f, 0xff },
      .surface = { 0x10, 0x15, 0x21, 0xff },
      .surface2 = { 0x17, 0x1e, 0x2f, 0xff },
      .border = { 0xff, 0xff, 0xff, 0x1a },
      .border_strong = { 0xff, 0xff, 0xff, 0x34 },
      .fg = { 0xf3, 0xf6, 0xfc, 0xff },
      .muted = { 0x8b, 0x9b, 0xb4, 0xff },
      .dim = { 0x5d, 0x6c, 0x85, 0xff },
      .accent = { 0x22, 0xd3, 0xee, 0xff },
      .accent_fg = { 0x04, 0x13, 0x18, 0xff },
      .accent_soft = { 0x22, 0xd3, 0xee, 0x26 },
      .accent_border = { 0x22, 0xd3, 0xee, 0x68 },
      .accent2 = { 0x8b, 0x5c, 0xf6, 0xff },
      .accent2_soft = { 0x8b, 0x5c, 0xf6, 0x26 },
      .ok = { 0x34, 0xd3, 0x99, 0xff },
      .ok_soft = { 0x34, 0xd3, 0x99, 0x24 },
      .warn = { 0xfb, 0xbf, 0x24, 0xff },
      .warn_soft = { 0xfb, 0xbf, 0x24, 0x26 },
      .danger = { 0xfb, 0x71, 0x85, 0xff },
      .danger_solid = { 0xe1, 0x1d, 0x48, 0xff },
      .danger_soft = { 0xf4, 0x3f, 0x5e, 0x26 },
      .danger_border = { 0xf4, 0x3f, 0x5e, 0x64 },
      .term_bg = { 0x05, 0x07, 0x0c, 0xff },
      .term_fg = { 0xcb, 0xd5, 0xe1, 0xff },
      .term_border = { 0xff, 0xff, 0xff, 0x18 },
  };
  static const ThemePalette kLightTheme{
      .bg = { 0xf3, 0xf6, 0xfb, 0xff },
      .surface = { 0xff, 0xff, 0xff, 0xff },
      .surface2 = { 0xe9, 0xef, 0xf8, 0xff },
      .border = { 0x0f, 0x17, 0x2a, 0x1c },
      .border_strong = { 0x0f, 0x17, 0x2a, 0x38 },
      .fg = { 0x0f, 0x17, 0x2a, 0xff },
      .muted = { 0x52, 0x62, 0x7a, 0xff },
      .dim = { 0x7b, 0x8b, 0xa3, 0xff },
      .accent = { 0x02, 0x84, 0xc7, 0xff },
      .accent_fg = { 0xff, 0xff, 0xff, 0xff },
      .accent_soft = { 0x02, 0x84, 0xc7, 0x1c },
      .accent_border = { 0x02, 0x84, 0xc7, 0x5e },
      .accent2 = { 0x63, 0x66, 0xf1, 0xff },
      .accent2_soft = { 0x63, 0x66, 0xf1, 0x1c },
      .ok = { 0x05, 0x96, 0x69, 0xff },
      .ok_soft = { 0x05, 0x96, 0x69, 0x1c },
      .warn = { 0xd9, 0x77, 0x06, 0xff },
      .warn_soft = { 0xd9, 0x77, 0x06, 0x1e },
      .danger = { 0xe1, 0x1d, 0x48, 0xff },
      .danger_solid = { 0xe1, 0x1d, 0x48, 0xff },
      .danger_soft = { 0xe1, 0x1d, 0x48, 0x1a },
      .danger_border = { 0xe1, 0x1d, 0x48, 0x55 },
      .term_bg = { 0x0d, 0x13, 0x20, 0xff },
      .term_fg = { 0xcb, 0xd5, 0xe1, 0xff },
      .term_border = { 0x0f, 0x17, 0x2a, 0x28 },
  };
  return light_theme_ ? kLightTheme : kDarkTheme;
}

void ScreenRecoveryUI::SetRgba(const RgbaColor& c) const {
  gr_color(c.r, c.g, c.b, c.a);
}

void ScreenRecoveryUI::LoadThemePreference() {
  std::unique_ptr<FILE, decltype(&fclose)> fp(fopen(kZeroOneThemePath, "re"), fclose);
  if (!fp) return;
  char buf[32] = {};
  if (fgets(buf, sizeof(buf), fp.get()) != nullptr) {
    light_theme_ = (strncmp(buf, "light", 5) == 0);
  }
}

void ScreenRecoveryUI::SaveThemePreference() const {
  // Best-effort persistence when /cache/recovery is mounted; silently ignored otherwise.
  std::unique_ptr<FILE, decltype(&fclose)> fp(fopen(kZeroOneThemePath, "we"), fclose);
  if (!fp) return;
  fputs(light_theme_ ? "light\n" : "dark\n", fp.get());
}

void ScreenRecoveryUI::SetColor(UIElement e) const {
  const auto& t = ActiveTheme();
  switch (e) {
    case UIElement::BATTERY_CRITICAL:
      SetRgba(t.danger);
      break;
    case UIElement::BATTERY_LOW:
      SetRgba(t.warn);
      break;
    case UIElement::BATTERY_MEDIUM:
      SetRgba(t.accent);
      break;
    case UIElement::BATTERY_HIGH:
      SetRgba(t.ok);
      break;
    case UIElement::INFO:
      SetRgba(t.muted);
      break;
    case UIElement::HEADER:
      SetRgba(t.accent);
      break;
    case UIElement::MENU:
      SetRgba(t.fg);
      break;
    case UIElement::MENU_SEL_BG:
    case UIElement::SCROLLBAR:
      SetRgba(t.accent);
      break;
    case UIElement::MENU_BG:
      SetRgba(t.surface);
      break;
    case UIElement::MENU_SEL_BG_ACTIVE:
      SetRgba(t.accent2);
      break;
    case UIElement::MENU_SEL_FG:
      SetRgba(t.accent_fg);
      break;
    case UIElement::LOG:
      SetRgba(t.term_fg);
      break;
    case UIElement::TEXT_FILL:
      SetRgba(t.bg);
      break;
    default:
      SetRgba(t.fg);
      break;
  }
}

void ScreenRecoveryUI::SelectAndShowBackgroundText(const std::vector<std::string>& locales_entries,
                                                   size_t sel) {
  SetLocale(locales_entries[sel]);
  std::vector<std::string> text_name = { "erasing_text", "error_text", "installing_text",
                                         "installing_security_text", "no_command_text" };
  std::unordered_map<std::string, std::unique_ptr<GRSurface>> surfaces;
  for (const auto& name : text_name) {
    auto text_image = LoadLocalizedBitmap(name);
    if (!text_image) {
      Print("Failed to load %s\n", name.c_str());
      return;
    }
    surfaces.emplace(name, std::move(text_image));
  }

  std::lock_guard<std::mutex> lg(updateMutex);
  gr_color(0, 0, 0, 255);
  gr_clear();

  int text_y = margin_height_;
  int text_x = margin_width_;
  int line_spacing = gr_sys_font()->char_height;  // Put some extra space between images.
  // Write the header and descriptive texts.
  SetColor(UIElement::INFO);
  std::string header = "Show background text image";
  text_y += DrawTextLine(text_x, text_y, header, true);
  std::string locale_selection = android::base::StringPrintf(
      "Current locale: %s, %zu/%zu", locales_entries[sel].c_str(), sel + 1, locales_entries.size());
  // clang-format off
  std::vector<std::string> instruction = {
    locale_selection,
    "Use volume up/down to switch locales and power to exit."
  };
  // clang-format on
  text_y += DrawWrappedTextLines(text_x, text_y, instruction);

  // Iterate through the text images and display them in order for the current locale.
  for (const auto& p : surfaces) {
    text_y += line_spacing;
    SetColor(UIElement::LOG);
    text_y += DrawTextLine(text_x, text_y, p.first, false);
    gr_color(255, 255, 255, 255);
    gr_texticon(text_x, text_y, p.second.get());
    text_y += gr_get_height(p.second.get());
  }
  // Update the whole screen.
  gr_flip();
}

void ScreenRecoveryUI::CheckBackgroundTextImages() {
  // Load a list of locales embedded in one of the resource files.
  std::vector<std::string> locales_entries = get_locales_in_png("installing_text");
  if (locales_entries.empty()) {
    Print("Failed to load locales from the resource files\n");
    return;
  }
  std::string saved_locale = locale_;
  size_t selected = 0;
  SelectAndShowBackgroundText(locales_entries, selected);

  FlushKeys();
  while (true) {
    InputEvent evt = WaitInputEvent();
    if (evt.type() == EventType::EXTRA) {
      if (evt.key() == static_cast<int>(KeyError::INTERRUPTED)) break;
    }
    if (evt.type() == EventType::KEY) {
      if (evt.key() == KEY_POWER || evt.key() == KEY_ENTER) {
        break;
      } else if (evt.key() == KEY_UP || evt.key() == KEY_VOLUMEUP) {
        selected = (selected == 0) ? locales_entries.size() - 1 : selected - 1;
        SelectAndShowBackgroundText(locales_entries, selected);
      } else if (evt.key() == KEY_DOWN || evt.key() == KEY_VOLUMEDOWN) {
        selected = (selected == locales_entries.size() - 1) ? 0 : selected + 1;
        SelectAndShowBackgroundText(locales_entries, selected);
      }
    }
  }

  SetLocale(saved_locale);
}

int ScreenRecoveryUI::ScreenWidth() const {
  return gr_fb_width();
}

int ScreenRecoveryUI::ScreenHeight() const {
  return gr_fb_height();
}

int ScreenRecoveryUI::MenuContentWidth() const {
  const int padding = MenuItemPadding();
  const int card_right = ScreenWidth() - padding;
  const int text_x = std::max(margin_width_ + kMenuIndent, padding + padding / 2);
  return std::max(0, card_right - text_x);
}

void ScreenRecoveryUI::DrawSurface(const GRSurface* surface, int sx, int sy, int w, int h, int dx,
                                   int dy) const {
  gr_blit(surface, sx, sy, w, h, dx, dy);
}

int ScreenRecoveryUI::DrawHorizontalRule(int y) const {
  gr_fill(0, y + 4, ScreenWidth(), y + 6);
  return 8;
}

void ScreenRecoveryUI::DrawHighlightBar(int x, int y, int width, int height) const {
  DrawHighlightBar(x, y, width, height, true, true);
}

void ScreenRecoveryUI::DrawHighlightBar(int x, int y, int width, int height, bool round_top,
                                        bool round_bottom) const {
  DrawRoundedRect(x, y, width, height, round_top, round_bottom);
}

void ScreenRecoveryUI::DrawRoundedRect(int x, int y, int width, int height, bool round_top,
                                       bool round_bottom) const {
  const int r = std::min(PixelsFromDp(16), std::min(width, height) / 2);
  DrawRoundedRectCorners(x, y, width, height, round_top ? r : 0, round_bottom ? r : 0);
}

void ScreenRecoveryUI::DrawRoundedRectCorners(int x, int y, int width, int height, int top_radius,
                                              int bottom_radius) const {
  const int fb_width = gr_fb_width();
  const int fb_height = gr_fb_height();
  const int left = std::max(0, x);
  const int top = std::max(0, y);
  const int right = std::min(fb_width, x + width);
  const int bottom = std::min(fb_height, y + height);
  if (right <= left || bottom <= top || width <= 0 || height <= 0) return;

  int tr = std::clamp(top_radius, 0, width / 2);
  int br = std::clamp(bottom_radius, 0, width / 2);
  if (tr + br > height) {
    const int half = height / 2;
    tr = std::min(tr, half);
    br = std::min(br, height - tr);
  }

  for (int row = top; row < bottom; ++row) {
    const int relative_y = row - y;
    int inset = 0;
    if (tr > 0 && relative_y < tr) {
      const double dy = tr - relative_y - 0.5;
      const double inside = static_cast<double>(tr) * tr - dy * dy;
      inset = inside > 0 ? tr - static_cast<int>(std::sqrt(inside)) : tr;
    } else if (br > 0 && relative_y >= height - br) {
      const double dy = relative_y - (height - br) + 0.5;
      const double inside = static_cast<double>(br) * br - dy * dy;
      inset = inside > 0 ? br - static_cast<int>(std::sqrt(inside)) : br;
    }
    const int row_left = std::max(left, x + inset);
    const int row_right = std::min(right, x + width - inset);
    if (row_right > row_left) gr_fill(row_left, row, row_right, row + 1);
  }
}

void ScreenRecoveryUI::DrawRoundedBorder(int x, int y, int width, int height, int top_radius,
                                         int bottom_radius, int thickness) const {
  if (thickness <= 0 || width <= thickness * 2 || height <= thickness * 2) return;
  const int fb_width = gr_fb_width();
  const int fb_height = gr_fb_height();
  const int left = std::max(0, x);
  const int top = std::max(0, y);
  const int right = std::min(fb_width, x + width);
  const int bottom = std::min(fb_height, y + height);
  if (right <= left || bottom <= top) return;

  int tr = std::clamp(top_radius, 0, width / 2);
  int br = std::clamp(bottom_radius, 0, width / 2);
  if (tr + br > height) {
    const int half = height / 2;
    tr = std::min(tr, half);
    br = std::min(br, height - tr);
  }

  const int inner_h = height - thickness * 2;
  const int inner_w = width - thickness * 2;
  const int itr = std::clamp(tr - thickness, 0, inner_w / 2);
  const int ibr = std::clamp(br - thickness, 0, inner_w / 2);

  auto row_inset = [](int rel_y, int h, int top_r, int bot_r) -> int {
    if (top_r > 0 && rel_y < top_r) {
      const double dy = top_r - rel_y - 0.5;
      const double inside = static_cast<double>(top_r) * top_r - dy * dy;
      return inside > 0 ? top_r - static_cast<int>(std::sqrt(inside)) : top_r;
    }
    if (bot_r > 0 && rel_y >= h - bot_r) {
      const double dy = rel_y - (h - bot_r) + 0.5;
      const double inside = static_cast<double>(bot_r) * bot_r - dy * dy;
      return inside > 0 ? bot_r - static_cast<int>(std::sqrt(inside)) : bot_r;
    }
    return 0;
  };

  for (int row = top; row < bottom; ++row) {
    const int rel_y = row - y;
    const int out_inset = row_inset(rel_y, height, tr, br);
    const int out_l = std::max(left, x + out_inset);
    const int out_r = std::min(right, x + width - out_inset);
    if (out_r <= out_l) continue;

    if (rel_y < thickness || rel_y >= height - thickness) {
      gr_fill(out_l, row, out_r, row + 1);
    } else {
      const int in_inset = row_inset(rel_y - thickness, inner_h, itr, ibr);
      const int in_l = std::min(out_r, std::max(out_l + thickness, x + thickness + in_inset));
      const int in_r =
          std::max(out_l, std::min(out_r - thickness, x + width - thickness - in_inset));
      if (in_l > out_l) gr_fill(out_l, row, in_l, row + 1);
      if (out_r > in_r) gr_fill(in_r, row, out_r, row + 1);
    }
  }
}

void ScreenRecoveryUI::DrawCircle(int cx, int cy, int radius) const {
  if (radius <= 0) return;
  DrawRoundedRectCorners(cx - radius, cy - radius, radius * 2, radius * 2, radius, radius);
}

void ScreenRecoveryUI::DrawVectorIcon(int cx, int cy, int size, IconGlyph glyph) const {
  const int half = std::max(4, size / 2);
  const int st = std::max(2, size / 8);

  auto fill_clipped = [](int x1, int y1, int x2, int y2) {
    const int l = std::max(0, x1);
    const int t = std::max(0, y1);
    const int r = std::min(gr_fb_width(), x2);
    const int b = std::min(gr_fb_height(), y2);
    if (r > l && b > t) gr_fill(l, t, r, b);
  };

  auto draw_diag = [&](int x0, int y0, int x1, int y1, int thick) {
    const int steps = std::max(std::abs(x1 - x0), std::abs(y1 - y0));
    if (steps <= 0) {
      fill_clipped(x0 - thick / 2, y0 - thick / 2, x0 + (thick + 1) / 2, y0 + (thick + 1) / 2);
      return;
    }
    for (int i = 0; i <= steps; ++i) {
      const int px = x0 + (x1 - x0) * i / steps;
      const int py = y0 + (y1 - y0) * i / steps;
      fill_clipped(px - thick / 2, py - thick / 2, px + (thick + 1) / 2, py + (thick + 1) / 2);
    }
  };

  switch (glyph) {
    case IconGlyph::REBOOT: {
      // Open circular ring + top-right arrowhead
      const int r = half - st / 2;
      const int r_in = std::max(1, r - st);
      for (int dy = -r; dy <= r; ++dy) {
        const double out_sq = static_cast<double>(r) * r - static_cast<double>(dy) * dy;
        if (out_sq <= 0) continue;
        const int ox = static_cast<int>(std::sqrt(out_sq));
        const double in_sq = static_cast<double>(r_in) * r_in - static_cast<double>(dy) * dy;
        const int ix = in_sq > 0 ? static_cast<int>(std::sqrt(in_sq)) : 0;
        const int py = cy + dy;
        // Leave clean gap in upper-right quadrant (dy < -r/5 && x > r/4)
        fill_clipped(cx - ox, py, cx - ix, py + 1);
        if (dy >= -r / 4) {
          fill_clipped(cx + ix, py, cx + ox, py + 1);
        } else if (ix == 0) {
          fill_clipped(cx - ox, py, cx + ox / 2, py + 1);
        }
      }
      // Arrowhead at top-right
      const int ax = cx + r / 2;
      const int ay = cy - r + st;
      draw_diag(ax - st, ay - st, ax + st, ay + st / 2, st);
      draw_diag(ax + st, ay + st / 2, ax - st / 2, ay + st * 2, st);
      break;
    }
    case IconGlyph::DOWNLOAD: {
      // Downward arrow + tray
      fill_clipped(cx - st / 2, cy - half + st, cx + (st + 1) / 2, cy + half / 3);
      draw_diag(cx - half / 2, cy - st / 2, cx, cy + half / 3, st);
      draw_diag(cx + half / 2, cy - st / 2, cx, cy + half / 3, st);
      // Tray
      const int ty = cy + half - st;
      fill_clipped(cx - half + st, ty - st / 2, cx + half - st, ty + (st + 1) / 2);
      fill_clipped(cx - half + st, cy + half / 4, cx - half + st * 2, ty + (st + 1) / 2);
      fill_clipped(cx + half - st * 2, cy + half / 4, cx + half - st, ty + (st + 1) / 2);
      break;
    }
    case IconGlyph::WIPE: {
      // Trash lid + outline bin + 2 vertical bars
      const int bw = half * 7 / 5;
      const int bx = cx - bw / 2;
      const int top_y = cy - half + st * 2;
      const int bot_y = cy + half - st / 2;
      // Handle & lid
      fill_clipped(cx - bw / 4, cy - half, cx + bw / 4, top_y - st / 2);
      fill_clipped(bx - st, top_y - st / 2, bx + bw + st, top_y + (st + 1) / 2);
      // Bin walls
      fill_clipped(bx, top_y + st, bx + st, bot_y);
      fill_clipped(bx + bw - st, top_y + st, bx + bw, bot_y);
      fill_clipped(bx, bot_y - st, bx + bw, bot_y);
      // Inner slits
      fill_clipped(cx - bw / 5, top_y + st * 2, cx - bw / 5 + st, bot_y - st * 2);
      fill_clipped(cx + bw / 5 - st, top_y + st * 2, cx + bw / 5, bot_y - st * 2);
      break;
    }
    case IconGlyph::SLIDERS: {
      const int lw = half * 2 - st * 2;
      const int lx = cx - lw / 2;
      const int ys[3] = { cy - half * 2 / 3, cy, cy + half * 2 / 3 };
      const int kx[3] = { cx - lw / 5, cx + lw / 4, cx - lw / 8 };
      const int kr = std::max(st, half / 4);
      for (int i = 0; i < 3; ++i) {
        fill_clipped(lx, ys[i] - st / 2, lx + lw, ys[i] + (st + 1) / 2);
        DrawCircle(kx[i], ys[i], kr);
      }
      break;
    }
    case IconGlyph::FASTBOOT: {
      // Crisp lightning bolt
      draw_diag(cx + half / 4, cy - half + st, cx - half / 3, cy + st / 2, st + 1);
      fill_clipped(cx - half / 3, cy - st / 2, cx + half / 3, cy + (st + 1) / 2);
      draw_diag(cx + half / 3, cy - st / 2, cx - half / 4, cy + half - st, st + 1);
      break;
    }
    case IconGlyph::BOOTLOADER: {
      // Chip box + pins
      const int cw = half * 6 / 5;
      const int cx0 = cx - cw / 2;
      const int cy0 = cy - cw / 2;
      DrawRoundedBorder(cx0, cy0, cw, cw, st, st, st);
      fill_clipped(cx - cw / 5, cy - cw / 5, cx + cw / 5, cy + cw / 5);
      // Pins on 4 sides
      const int pin = std::max(2, half / 4);
      for (int off : { -cw / 4, cw / 4 }) {
        fill_clipped(cx + off - st / 2, cy0 - pin, cx + off + (st + 1) / 2, cy0);
        fill_clipped(cx + off - st / 2, cy0 + cw, cx + off + (st + 1) / 2, cy0 + cw + pin);
        fill_clipped(cx0 - pin, cy + off - st / 2, cx0, cy + off + (st + 1) / 2);
        fill_clipped(cx0 + cw, cy + off - st / 2, cx0 + cw + pin, cy + off + (st + 1) / 2);
      }
      break;
    }
    case IconGlyph::POWER: {
      const int r = half - st / 2;
      const int r_in = std::max(1, r - st);
      for (int dy = -r; dy <= r; ++dy) {
        if (dy < -r / 2) continue;
        const double out_sq = static_cast<double>(r) * r - static_cast<double>(dy) * dy;
        if (out_sq <= 0) continue;
        const int ox = static_cast<int>(std::sqrt(out_sq));
        const double in_sq = static_cast<double>(r_in) * r_in - static_cast<double>(dy) * dy;
        const int ix = in_sq > 0 ? static_cast<int>(std::sqrt(in_sq)) : 0;
        const int py = cy + dy;
        if (ix > 0) {
          fill_clipped(cx - ox, py, cx - ix, py + 1);
          fill_clipped(cx + ix, py, cx + ox, py + 1);
        } else {
          fill_clipped(cx - ox, py, cx + ox, py + 1);
        }
      }
      // Vertical top stem
      fill_clipped(cx - st / 2, cy - half, cx + (st + 1) / 2, cy + st / 2);
      break;
    }
    case IconGlyph::TERMINAL: {
      // >_ prompt inside rounded frame
      const int fw = half * 2 - st;
      const int fh = half * 3 / 2;
      DrawRoundedBorder(cx - fw / 2, cy - fh / 2, fw, fh, st * 2, st * 2, st);
      draw_diag(cx - fw / 4, cy - fh / 5, cx - fw / 12, cy, st);
      draw_diag(cx - fw / 12, cy, cx - fw / 4, cy + fh / 5, st);
      fill_clipped(cx, cy + fh / 5 - st / 2, cx + fw / 4, cy + fh / 5 + (st + 1) / 2);
      break;
    }
    case IconGlyph::MOUNT: {
      // Stacked storage bars
      const int bw = half * 7 / 4;
      const int bh = std::max(st * 2, half * 3 / 5);
      DrawRoundedBorder(cx - bw / 2, cy - bh - st / 2, bw, bh, st, st, st);
      DrawRoundedBorder(cx - bw / 2, cy + st / 2, bw, bh, st, st, st);
      DrawCircle(cx + bw / 3, cy - bh / 2 - st / 2, std::max(2, st / 2 + 1));
      DrawCircle(cx + bw / 3, cy + bh / 2 + st / 2, std::max(2, st / 2 + 1));
      break;
    }
    case IconGlyph::SWAP: {
      // Right arrow top, left arrow bottom
      const int len = half * 3 / 2;
      const int y1 = cy - half / 3;
      const int y2 = cy + half / 3;
      fill_clipped(cx - len / 2, y1 - st / 2, cx + len / 2, y1 + (st + 1) / 2);
      draw_diag(cx + len / 4, y1 - half / 3, cx + len / 2, y1, st);
      draw_diag(cx + len / 2, y1, cx + len / 4, y1 + half / 3, st);
      fill_clipped(cx - len / 2, y2 - st / 2, cx + len / 2, y2 + (st + 1) / 2);
      draw_diag(cx - len / 4, y2 - half / 3, cx - len / 2, y2, st);
      draw_diag(cx - len / 2, y2, cx - len / 4, y2 + half / 3, st);
      break;
    }
    case IconGlyph::USB: {
      // Central stem + tip + two branches
      fill_clipped(cx - st / 2, cy - half + st, cx + (st + 1) / 2, cy + half - st);
      DrawCircle(cx, cy + half - st * 2, std::max(st, half / 4));
      draw_diag(cx, cy + st, cx - half / 2, cy - st, st);
      draw_diag(cx, cy, cx + half / 2, cy - half / 3, st);
      DrawCircle(cx - half / 2, cy - st, std::max(2, st));
      fill_clipped(cx + half / 2 - st, cy - half / 3 - st, cx + half / 2 + st,
                   cy - half / 3 + st);
      break;
    }
    case IconGlyph::BACK: {
      draw_diag(cx + half / 4, cy - half * 3 / 5, cx - half / 3, cy, st);
      draw_diag(cx - half / 3, cy, cx + half / 4, cy + half * 3 / 5, st);
      break;
    }
    case IconGlyph::CHEVRON_RIGHT: {
      draw_diag(cx - half / 4, cy - half / 2, cx + half / 4, cy, st);
      draw_diag(cx + half / 4, cy, cx - half / 4, cy + half / 2, st);
      break;
    }
    case IconGlyph::SUN: {
      const int core = std::max(3, half * 2 / 5);
      DrawCircle(cx, cy, core);
      const int ray_in = core + st;
      const int ray_out = half;
      // Cardinal rays
      fill_clipped(cx - st / 2, cy - ray_out, cx + (st + 1) / 2, cy - ray_in);
      fill_clipped(cx - st / 2, cy + ray_in, cx + (st + 1) / 2, cy + ray_out);
      fill_clipped(cx - ray_out, cy - st / 2, cx - ray_in, cy + (st + 1) / 2);
      fill_clipped(cx + ray_in, cy - st / 2, cx + ray_out, cy + (st + 1) / 2);
      // Diagonal rays
      const int d_in = ray_in * 7 / 10;
      const int d_out = ray_out * 7 / 10;
      draw_diag(cx - d_in, cy - d_in, cx - d_out, cy - d_out, st);
      draw_diag(cx + d_in, cy - d_in, cx + d_out, cy - d_out, st);
      draw_diag(cx - d_in, cy + d_in, cx - d_out, cy + d_out, st);
      draw_diag(cx + d_in, cy + d_in, cx + d_out, cy + d_out, st);
      break;
    }
    case IconGlyph::MOON: {
      // Pure foreground crescent (alpha-safe without erasing background)
      const int r = half - st / 2;
      const int cut_cx = cx + r * 5 / 9;
      const int cut_cy = cy - r / 5;
      const int cut_r = r * 7 / 8;
      for (int dy = -r; dy <= r; ++dy) {
        const double sq = static_cast<double>(r) * r - static_cast<double>(dy) * dy;
        if (sq <= 0) continue;
        const int ox = static_cast<int>(std::sqrt(sq));
        const int py = cy + dy;
        const int cdy = py - cut_cy;
        const double csq = static_cast<double>(cut_r) * cut_r - static_cast<double>(cdy) * cdy;
        if (csq <= 0) {
          fill_clipped(cx - ox, py, cx + ox, py + 1);
        } else {
          const int cox = static_cast<int>(std::sqrt(csq));
          const int cut_l = cut_cx - cox;
          const int cut_r_edge = cut_cx + cox;
          if (cut_l > cx - ox) fill_clipped(cx - ox, py, std::min(cx + ox, cut_l), py + 1);
          if (cx + ox > cut_r_edge) fill_clipped(std::max(cx - ox, cut_r_edge), py, cx + ox, py + 1);
        }
      }
      break;
    }
    case IconGlyph::WARN: {
      // Bold exclamation mark
      fill_clipped(cx - st / 2, cy - half + st, cx + (st + 1) / 2, cy + st);
      DrawCircle(cx, cy + half - st * 2, std::max(2, st * 2 / 3));
      break;
    }
    case IconGlyph::CANCEL: {
      const int d = half * 3 / 5;
      draw_diag(cx - d, cy - d, cx + d, cy + d, st);
      draw_diag(cx + d, cy - d, cx - d, cy + d, st);
      break;
    }
    case IconGlyph::CHECK: {
      draw_diag(cx - half / 2, cy, cx - half / 8, cy + half * 2 / 5, st);
      draw_diag(cx - half / 8, cy + half * 2 / 5, cx + half * 3 / 5, cy - half * 2 / 5, st);
      break;
    }
  }
}

ScreenRecoveryUI::IconGlyph ScreenRecoveryUI::InferIconForLabel(const std::string& label,
                                                                bool* is_danger) const {
  if (is_danger) *is_danger = false;
  if (ContainsCaseInsensitive(label, "migrate") || ContainsCaseInsensitive(label, "keep data")) {
    return IconGlyph::SWAP;
  }
  if (ContainsCaseInsensitive(label, "verify & enable") ||
      ContainsCaseInsensitive(label, "dfe marker")) {
    return IconGlyph::CHECK;
  }
  if (ContainsCaseInsensitive(label, "format") || ContainsCaseInsensitive(label, "wipe") ||
      ContainsCaseInsensitive(label, "factory") || ContainsCaseInsensitive(label, "encryption") ||
      ContainsCaseInsensitive(label, "dfe")) {
    if (is_danger) *is_danger = true;
    return IconGlyph::WIPE;
  }
  if (ContainsCaseInsensitive(label, "power off") || ContainsCaseInsensitive(label, "shutdown")) {
    if (is_danger) *is_danger = true;
    return IconGlyph::POWER;
  }
  if (ContainsCaseInsensitive(label, "fastboot")) return IconGlyph::FASTBOOT;
  if (ContainsCaseInsensitive(label, "bootloader")) return IconGlyph::BOOTLOADER;
  if (ContainsCaseInsensitive(label, "adb") || ContainsCaseInsensitive(label, "sideload")) {
    return IconGlyph::USB;
  }
  if (ContainsCaseInsensitive(label, "install") || ContainsCaseInsensitive(label, "apply") ||
      ContainsCaseInsensitive(label, "update") || ContainsCaseInsensitive(label, "sdcard") ||
      ContainsCaseInsensitive(label, ".zip")) {
    return IconGlyph::DOWNLOAD;
  }
  if (ContainsCaseInsensitive(label, "reboot") || ContainsCaseInsensitive(label, "recovery")) {
    return IconGlyph::REBOOT;
  }
  if (ContainsCaseInsensitive(label, "mount")) return IconGlyph::MOUNT;
  if (ContainsCaseInsensitive(label, "log")) return IconGlyph::TERMINAL;
  if (ContainsCaseInsensitive(label, "slot")) return IconGlyph::SWAP;
  if (ContainsCaseInsensitive(label, "cancel") || ContainsCaseInsensitive(label, "no")) {
    return IconGlyph::CANCEL;
  }
  if (ContainsCaseInsensitive(label, "yes") || ContainsCaseInsensitive(label, "confirm")) {
    return IconGlyph::CHECK;
  }
  return IconGlyph::SLIDERS;
}

bool ScreenRecoveryUI::DrawStyledMenuItem(int x, int y, int width, int height,
                                          const std::string& label, bool selected, bool long_press,
                                          bool is_first, bool is_last) const {
  if (width <= 0 || height <= 0) return false;
  const auto& t = ActiveTheme();
  const int gap = std::max(2, PixelsFromDp(2));
  const int card_y = y + gap;
  const int card_h = std::max(1, height - gap * 2);
  const int r_outer = std::min(PixelsFromDp(18), card_h / 2);
  const int r_inner = std::min(PixelsFromDp(7), card_h / 2);
  const int top_r = is_first ? r_outer : r_inner;
  const int bot_r = is_last ? r_outer : r_inner;

  bool is_danger = false;
  const IconGlyph glyph = InferIconForLabel(label, &is_danger);

  // Card background
  if (selected) {
    if (long_press) {
      SetRgba(t.accent2);
    } else if (is_danger) {
      SetRgba(t.danger_solid);
    } else {
      SetRgba(t.accent);
    }
    DrawRoundedRectCorners(x, card_y, width, card_h, top_r, bot_r);
  } else {
    SetRgba(t.surface);
    DrawRoundedRectCorners(x, card_y, width, card_h, top_r, bot_r);
    SetRgba(is_danger ? t.danger_border : t.border);
    DrawRoundedBorder(x, card_y, width, card_h, top_r, bot_r, 1);
  }

  // Left semantic icon badge
  const int pad_x = std::max(PixelsFromDp(12), MenuItemPadding() / 2);
  const int badge_sz = std::clamp(card_h - PixelsFromDp(14), PixelsFromDp(28), PixelsFromDp(42));
  const int badge_x = x + pad_x;
  const int badge_y = card_y + (card_h - badge_sz) / 2;
  const int badge_r = std::min(PixelsFromDp(11), badge_sz / 3);

  RgbaColor badge_bg = t.accent_soft;
  RgbaColor icon_fg = t.accent;
  if (is_danger) {
    badge_bg = t.danger_soft;
    icon_fg = t.danger;
  } else if (glyph == IconGlyph::FASTBOOT) {
    badge_bg = t.warn_soft;
    icon_fg = t.warn;
  } else if (glyph == IconGlyph::BOOTLOADER || glyph == IconGlyph::DOWNLOAD ||
             glyph == IconGlyph::USB) {
    badge_bg = t.accent2_soft;
    icon_fg = t.accent2;
  } else if (glyph == IconGlyph::MOUNT || glyph == IconGlyph::SWAP ||
             glyph == IconGlyph::SLIDERS || glyph == IconGlyph::CHECK) {
    badge_bg = t.ok_soft;
    icon_fg = t.ok;
  } else if (glyph == IconGlyph::CANCEL) {
    badge_bg = t.surface2;
    icon_fg = t.muted;
  }

  if (selected) {
    const RgbaColor sel_fg =
        (is_danger || long_press) ? RgbaColor{ 0xff, 0xff, 0xff, 0xff } : t.accent_fg;
    SetRgba({ sel_fg.r, sel_fg.g, sel_fg.b, 0x26 });
    DrawRoundedRectCorners(badge_x, badge_y, badge_sz, badge_sz, badge_r, badge_r);
    SetRgba(sel_fg);
  } else {
    SetRgba(badge_bg);
    DrawRoundedRectCorners(badge_x, badge_y, badge_sz, badge_sz, badge_r, badge_r);
    SetRgba(icon_fg);
  }
  DrawVectorIcon(badge_x + badge_sz / 2, badge_y + badge_sz / 2, badge_sz * 55 / 100, glyph);

  // Right chevron / selection check
  const int chev_space = PixelsFromDp(26);
  const int chev_cx = x + width - pad_x - PixelsFromDp(6);
  const int chev_cy = card_y + card_h / 2;
  if (selected) {
    const RgbaColor sel_fg =
        (is_danger || long_press) ? RgbaColor{ 0xff, 0xff, 0xff, 0xff } : t.accent_fg;
    SetRgba(sel_fg);
    DrawVectorIcon(chev_cx, chev_cy, PixelsFromDp(14), IconGlyph::CHEVRON_RIGHT);
  } else {
    SetRgba(t.dim);
    DrawVectorIcon(chev_cx, chev_cy, PixelsFromDp(13), IconGlyph::CHEVRON_RIGHT);
  }

  // Label text (trimmed & clipped safely to card interior)
  const int text_x = badge_x + badge_sz + PixelsFromDp(12);
  const int max_text_w = std::max(0, (x + width - pad_x - chev_space) - text_x);
  const std::string clean_label = TruncateLabel(TrimLeadingWhitespace(label), max_text_w,
                                                MenuCharWidth());
  const int text_y = card_y + (card_h - MenuCharHeight()) / 2;
  if (selected) {
    const RgbaColor sel_fg =
        (is_danger || long_press) ? RgbaColor{ 0xff, 0xff, 0xff, 0xff } : t.accent_fg;
    SetRgba(sel_fg);
  } else {
    SetRgba(is_danger ? t.danger : t.fg);
  }
  gr_text(gr_menu_font(), text_x, text_y, clean_label.c_str(), selected);

  return true;
}

void ScreenRecoveryUI::DrawScrollBar(int y, int height) const {
  int x = ScreenWidth() - margin_width_;
  int width = std::max(6, PixelsFromDp(3));
  DrawRoundedRect(x - width, y, width, height, true, true);
}

void ScreenRecoveryUI::DrawFill(int x, int y, int w, int h) const {
  gr_fill(x, y, w, h);
}

void ScreenRecoveryUI::DrawTextIcon(int x, int y, const GRSurface* surface) const {
  gr_texticon(x, y, surface);
}

int ScreenRecoveryUI::DrawTextLine(int x, int y, const std::string& line, bool bold) const {
  gr_text(gr_sys_font(), x, y, line.c_str(), bold);
  return char_height_ + 4;
}

int ScreenRecoveryUI::DrawTextLines(int x, int y, const std::vector<std::string>& lines) const {
  int offset = 0;
  for (const auto& line : lines) {
    offset += DrawTextLine(x, y + offset, line, false);
  }
  return offset;
}

int ScreenRecoveryUI::DrawWrappedTextLines(int x, int y,
                                           const std::vector<std::string>& lines) const {
  // Keep symmetrical margins based on the given offset (i.e. x).
  size_t text_cols = (ScreenWidth() - x * 2) / char_width_;
  int offset = 0;
  for (const auto& line : lines) {
    size_t next_start = 0;
    while (next_start < line.size()) {
      std::string sub = line.substr(next_start, text_cols + 1);
      if (sub.size() <= text_cols) {
        next_start += sub.size();
      } else {
        // Line too long and must be wrapped to text_cols columns.
        size_t last_space = sub.find_last_of(" \t\n");
        if (last_space == std::string::npos) {
          // No space found, just draw as much as we can.
          sub.resize(text_cols);
          next_start += text_cols;
        } else {
          sub.resize(last_space);
          next_start += last_space + 1;
        }
      }
      offset += DrawTextLine(x, y + offset, sub, false);
    }
  }
  return offset;
}

void ScreenRecoveryUI::SetTitle(const std::vector<std::string>& lines) {
  title_lines_ = lines;
}

std::vector<std::string> ScreenRecoveryUI::GetMenuHelpMessage() const {
  // clang-format off
  static std::vector<std::string> REGULAR_HELP{
    "Use the volume up/down keys to navigate.",
    "Use the power key to select.",
  };
  static std::vector<std::string> LONG_PRESS_HELP{
    "Any button cycles highlight.",
    "Long-press activates.",
  };
  static const std::vector<std::string> NO_HELP = {};
  // clang-format on
  return HasTouchScreen() ? NO_HELP : HasThreeButtons() ? REGULAR_HELP : LONG_PRESS_HELP;
}

bool ScreenRecoveryUI::IsBentoHomeLocked() const {
  return menu_ != nullptr && menu_->IsTextMenu() && menu_->IsMain() && menu_->ItemsCount() == 4 &&
         !fastbootd_logo_enabled_;
}

int ScreenRecoveryUI::DrawTopBarLocked(int y) {
  const auto& t = ActiveTheme();
  const int pad_x = std::max(margin_width_ + PixelsFromDp(16), MenuItemPadding());
  const int pill_h = std::max(char_height_ + PixelsFromDp(10), PixelsFromDp(30));
  const int pill_r = pill_h / 2;
  top_bar_y_ = y;
  top_bar_h_ = pill_h;
  slot_pill_rect_ = {};

  const std::string slot_suffix = android::base::GetProperty("ro.boot.slot_suffix", "");
  std::string slot_label = "RECOVERY";
  RgbaColor dot_color = t.ok;
  bool has_ab_slot = false;
  if (slot_suffix == "_a" || slot_suffix == "a") {
    slot_label = "SLOT A";
    dot_color = t.ok;
    has_ab_slot = true;
  } else if (slot_suffix == "_b" || slot_suffix == "b") {
    slot_label = "SLOT B";
    dot_color = t.accent2;
    has_ab_slot = true;
  }

  const int dot_r = std::max(3, PixelsFromDp(4));
  const int inner_pad = PixelsFromDp(12);
  const int text_w = static_cast<int>(slot_label.size()) * char_width_;
  const int pill_w = inner_pad + dot_r * 2 + PixelsFromDp(8) + text_w + inner_pad;

  SetRgba(t.surface);
  DrawRoundedRectCorners(pad_x, y, pill_w, pill_h, pill_r, pill_r);
  SetRgba(t.border);
  DrawRoundedBorder(pad_x, y, pill_w, pill_h, pill_r, pill_r, 1);

  SetRgba(dot_color);
  DrawCircle(pad_x + inner_pad + dot_r, y + pill_h / 2, dot_r);

  SetRgba(t.fg);
  gr_text(gr_sys_font(), pad_x + inner_pad + dot_r * 2 + PixelsFromDp(8),
          y + (pill_h - char_height_) / 2, slot_label.c_str(), true);

  if (has_ab_slot && IsBentoHomeLocked()) {
    slot_pill_rect_ = { pad_x - PixelsFromDp(4), y - PixelsFromDp(4), pill_w + PixelsFromDp(8),
                        pill_h + PixelsFromDp(8) };
  }

  return pill_h + PixelsFromDp(12);
}

int ScreenRecoveryUI::DrawBrandHeaderLocked(int y) {
  const auto& t = ActiveTheme();
  const int pad_x = std::max(margin_width_ + PixelsFromDp(16), MenuItemPadding());
  const int header_h = std::max(PixelsFromDp(48), menu_char_height_ + char_height_ + PixelsFromDp(4));
  back_btn_rect_ = {};
  theme_btn_rect_ = {};

  // Right-side Theme Toggle Pill ("LIGHT" with Sun in dark mode, "DARK" with Moon in light mode)
  const std::string theme_text = light_theme_ ? "DARK" : "LIGHT";
  const int pill_h = std::max(char_height_ + PixelsFromDp(12), PixelsFromDp(36));
  const int pill_r = pill_h / 2;
  const int icon_sz = std::max(PixelsFromDp(14), char_height_ * 7 / 10);
  const int pill_pad = PixelsFromDp(12);
  const int pill_w = pill_pad + icon_sz + PixelsFromDp(6) +
                     static_cast<int>(theme_text.size()) * char_width_ + pill_pad;
  const int pill_x = ScreenWidth() - pad_x - pill_w;
  const int pill_y = y + (header_h - pill_h) / 2;

  SetRgba(t.surface2);
  DrawRoundedRectCorners(pill_x, pill_y, pill_w, pill_h, pill_r, pill_r);
  SetRgba(t.border_strong);
  DrawRoundedBorder(pill_x, pill_y, pill_w, pill_h, pill_r, pill_r, 1);

  SetRgba(light_theme_ ? t.accent2 : t.warn);
  DrawVectorIcon(pill_x + pill_pad + icon_sz / 2, pill_y + pill_h / 2, icon_sz,
                 light_theme_ ? IconGlyph::MOON : IconGlyph::SUN);

  SetRgba(t.fg);
  gr_text(gr_sys_font(), pill_x + pill_pad + icon_sz + PixelsFromDp(6),
          pill_y + (pill_h - char_height_) / 2, theme_text.c_str(), true);

  // Generous touch hitbox around the theme toggle pill
  theme_btn_rect_ = { pill_x - PixelsFromDp(8), pill_y - PixelsFromDp(8),
                      pill_w + PixelsFromDp(16), pill_h + PixelsFromDp(16) };

  const int left_max_w = std::max(0, pill_x - PixelsFromDp(12) - pad_x);

  if (menu_ && !menu_->IsMain()) {
    // Sub-menu Back Button + Title
    const int back_sz = std::max(PixelsFromDp(42), pill_h);
    const int back_y = y + (header_h - back_sz) / 2;
    const int back_r = PixelsFromDp(13);
    const bool back_selected = (menu_->selection() == -1);

    if (back_selected) {
      SetRgba(t.accent);
      DrawRoundedRectCorners(pad_x, back_y, back_sz, back_sz, back_r, back_r);
      SetRgba(t.accent_fg);
    } else {
      SetRgba(t.surface);
      DrawRoundedRectCorners(pad_x, back_y, back_sz, back_sz, back_r, back_r);
      SetRgba(t.border);
      DrawRoundedBorder(pad_x, back_y, back_sz, back_sz, back_r, back_r, 1);
      SetRgba(t.fg);
    }
    DrawVectorIcon(pad_x + back_sz / 2, back_y + back_sz / 2, back_sz * 48 / 100, IconGlyph::BACK);
    back_btn_rect_ = { pad_x - PixelsFromDp(8), back_y - PixelsFromDp(8),
                       back_sz + PixelsFromDp(16), back_sz + PixelsFromDp(16) };

    std::string screen_title = "Menu";
    if (!menu_->Headers().empty()) {
      screen_title = TrimLeadingWhitespace(menu_->Headers()[0]);
    }
    const int title_x = pad_x + back_sz + PixelsFromDp(12);
    const int avail_w = std::max(0, pill_x - PixelsFromDp(12) - title_x);
    const std::string title_fit = TruncateLabel(screen_title, avail_w, menu_char_width_);
    SetRgba(t.fg);
    gr_text(gr_menu_font(), title_x, y + (header_h - menu_char_height_) / 2, title_fit.c_str(),
            true);
  } else {
    // Home or Fastbootd Brand Emblem + Title + Subtitle
    const int emblem_sz = std::max(PixelsFromDp(44), pill_h + PixelsFromDp(4));
    const int emblem_y = y + (header_h - emblem_sz) / 2;
    const int emblem_r = PixelsFromDp(13);

    SetRgba(fastbootd_logo_enabled_ ? t.warn : t.accent);
    DrawRoundedRectCorners(pad_x, emblem_y, emblem_sz, emblem_sz, emblem_r, emblem_r);
    if (!fastbootd_logo_enabled_) {
      // Accent corner jewel
      const int dot = std::max(3, emblem_sz / 8);
      SetRgba(t.accent2);
      DrawCircle(pad_x + emblem_sz - dot - PixelsFromDp(4), emblem_y + dot + PixelsFromDp(4), dot);
    }

    const char* badge_txt = fastbootd_logo_enabled_ ? "FB" : "01";
    const int badge_tw = 2 * menu_char_width_;
    if (badge_tw + PixelsFromDp(6) <= emblem_sz) {
      SetRgba(fastbootd_logo_enabled_ ? RgbaColor{ 0x07, 0x09, 0x0f, 0xff } : t.accent_fg);
      gr_text(gr_menu_font(), pad_x + (emblem_sz - badge_tw) / 2,
              emblem_y + (emblem_sz - menu_char_height_) / 2, badge_txt, true);
    } else {
      const int small_tw = 2 * char_width_;
      SetRgba(fastbootd_logo_enabled_ ? RgbaColor{ 0x07, 0x09, 0x0f, 0xff } : t.accent_fg);
      gr_text(gr_sys_font(), pad_x + (emblem_sz - small_tw) / 2,
              emblem_y + (emblem_sz - char_height_) / 2, badge_txt, true);
    }

    const int text_x = pad_x + emblem_sz + PixelsFromDp(12);
    const int text_avail = std::max(0, left_max_w - emblem_sz - PixelsFromDp(12));
    const std::string brand = fastbootd_logo_enabled_ ? "Fastbootd" : "ZeroOne";
    const std::string sub = fastbootd_logo_enabled_ ? "Userspace Fastboot" : "Recovery 2.0";

    const int block_h = menu_char_height_ + char_height_ + PixelsFromDp(2);
    const int block_y = y + (header_h - block_h) / 2;
    SetRgba(t.fg);
    gr_text(gr_menu_font(), text_x, block_y,
            TruncateLabel(brand, text_avail, menu_char_width_).c_str(), true);
    SetRgba(t.muted);
    gr_text(gr_sys_font(), text_x, block_y + menu_char_height_ + PixelsFromDp(2),
            TruncateLabel(sub, text_avail, char_width_).c_str(), false);
  }

  return header_h + PixelsFromDp(14);
}

int ScreenRecoveryUI::DrawBentoHomeLocked(int y) {
  const auto& t = ActiveTheme();
  const int pad_x = std::max(margin_width_ + PixelsFromDp(16), MenuItemPadding());
  const int content_w = std::max(0, ScreenWidth() - pad_x * 2);

  for (auto& r : bento_rects_) r = {};
  for (auto& r : quick_rects_) r = {};

  // 1. Telemetry Strip (3 columns: DEVICE | ANDROID | ADB)
  const int tele_h = std::max(char_height_ * 2 + PixelsFromDp(18), PixelsFromDp(56));
  const int tele_r = PixelsFromDp(16);
  SetRgba(t.surface);
  DrawRoundedRectCorners(pad_x, y, content_w, tele_h, tele_r, tele_r);
  SetRgba(t.border);
  DrawRoundedBorder(pad_x, y, content_w, tele_h, tele_r, tele_r, 1);

  const std::string device_name = android::base::GetProperty("ro.product.device", "onyx");
  const std::string android_ver = android::base::GetProperty("ro.build.version.release", "17");
  const std::string adbd_state = android::base::GetProperty("init.svc.adbd", "");
  const bool adb_running = (adbd_state == "running");

  const char* col_labels[3] = { "DEVICE", "ANDROID", "ADB" };
  const std::string col_vals[3] = {
      device_name,
      "Android " + android_ver,
      adb_running ? "Active" : "Standby",
  };
  const RgbaColor col_colors[3] = {
      t.fg,
      t.accent,
      adb_running ? t.ok : t.muted,
  };

  const int col_w = content_w / 3;
  const int col_pad = PixelsFromDp(10);
  const int label_y = y + (tele_h - (char_height_ * 2 + PixelsFromDp(4))) / 2;
  for (int i = 0; i < 3; ++i) {
    const int cx = pad_x + i * col_w;
    if (i > 0) {
      SetRgba(t.border);
      gr_fill(cx, y + PixelsFromDp(10), cx + 1, y + tele_h - PixelsFromDp(10));
    }
    const int avail = std::max(0, col_w - col_pad * 2);
    SetRgba(t.dim);
    gr_text(gr_sys_font(), cx + col_pad, label_y,
            TruncateLabel(col_labels[i], avail, char_width_).c_str(), false);
    SetRgba(col_colors[i]);
    gr_text(gr_sys_font(), cx + col_pad, label_y + char_height_ + PixelsFromDp(4),
            TruncateLabel(col_vals[i], avail, char_width_).c_str(), true);
  }
  y += tele_h + PixelsFromDp(16);

  // 2. Section label: ACTIONS
  SetRgba(t.dim);
  gr_text(gr_sys_font(), pad_x + PixelsFromDp(4), y, "PRIMARY ACTIONS", true);
  y += char_height_ + PixelsFromDp(8);

  // 3. 2x2 Bento Primary Grid (maps 1:1 to g_main_actions[0..3])
  const int grid_gap = PixelsFromDp(12);
  const int tile_w = std::max(1, (content_w - grid_gap) / 2);
  // Keep vertical proportions balanced across tall phones & smaller displays
  const int remain_h = ScreenHeight() - margin_height_ - y;
  const int desired_tile_h = std::max(menu_char_height_ + char_height_ + PixelsFromDp(64),
                                      PixelsFromDp(126));
  const int max_tile_h = std::max(PixelsFromDp(96), (remain_h - PixelsFromDp(180)) / 2);
  const int tile_h = std::min(desired_tile_h, max_tile_h);
  const int tile_r = PixelsFromDp(20);

  const std::string slot_suffix = android::base::GetProperty("ro.boot.slot_suffix", "");
  std::string reboot_sub = "Boot system";
  if (slot_suffix == "_a" || slot_suffix == "a") reboot_sub = "Boot Slot A";
  else if (slot_suffix == "_b" || slot_suffix == "b") reboot_sub = "Boot Slot B";

  struct BentoSpec {
    const char* title;
    std::string sub;
    IconGlyph glyph;
    bool is_hero;
    bool is_danger;
    RgbaColor badge_bg;
    RgbaColor icon_fg;
  };
  const BentoSpec specs[4] = {
      { "Reboot", reboot_sub, IconGlyph::REBOOT, true, false, t.accent_soft, t.accent },
      { "Install", "ADB & ZIP", IconGlyph::DOWNLOAD, false, false, t.accent2_soft, t.accent2 },
      { "Wipe / DFE", "Format & enc", IconGlyph::WIPE, false, true, t.danger_soft, t.danger },
      { "Advanced", "Tools & logs", IconGlyph::SLIDERS, false, false, t.ok_soft, t.ok },
  };

  const int selected_idx = menu_ ? menu_->selection() : 0;
  const bool lp = IsLongPress();

  for (int i = 0; i < 4; ++i) {
    const int row = i / 2;
    const int col = i % 2;
    const int tx = pad_x + col * (tile_w + grid_gap);
    const int ty = y + row * (tile_h + grid_gap);
    const bool sel = (selected_idx == i);
    const auto& sp = specs[i];

    bento_rects_[i] = { tx, ty, tile_w, tile_h };

    if (sel) {
      SetRgba(lp ? t.accent2 : (sp.is_danger ? t.danger_solid : t.accent));
      DrawRoundedRectCorners(tx, ty, tile_w, tile_h, tile_r, tile_r);
      SetRgba({ 0xff, 0xff, 0xff, 0x50 });
      DrawRoundedBorder(tx, ty, tile_w, tile_h, tile_r, tile_r, std::max(2, PixelsFromDp(2)));
    } else {
      SetRgba(t.surface);
      DrawRoundedRectCorners(tx, ty, tile_w, tile_h, tile_r, tile_r);
      if (sp.is_hero) {
        const unsigned char wash_a = light_theme_ ? 0x10 : 0x16;
        SetRgba({ t.accent.r, t.accent.g, t.accent.b, wash_a });
        DrawRoundedRectCorners(tx, ty, tile_w, tile_h, tile_r, tile_r);
        SetRgba(t.accent_border);
      } else if (sp.is_danger) {
        const unsigned char wash_a = light_theme_ ? 0x0e : 0x14;
        SetRgba({ t.danger.r, t.danger.g, t.danger.b, wash_a });
        DrawRoundedRectCorners(tx, ty, tile_w, tile_h, tile_r, tile_r);
        SetRgba(t.danger_border);
      } else {
        SetRgba(t.border);
      }
      DrawRoundedBorder(tx, ty, tile_w, tile_h, tile_r, tile_r, 1);
    }

    const int inner_p = PixelsFromDp(14);
    const int badge_sz = std::clamp(tile_h * 34 / 100, PixelsFromDp(34), PixelsFromDp(44));
    const int badge_r = std::min(PixelsFromDp(12), badge_sz / 3);
    const RgbaColor sel_fg =
        (sp.is_danger || lp) ? RgbaColor{ 0xff, 0xff, 0xff, 0xff } : t.accent_fg;

    if (sel) {
      SetRgba({ sel_fg.r, sel_fg.g, sel_fg.b, 0x26 });
      DrawRoundedRectCorners(tx + inner_p, ty + inner_p, badge_sz, badge_sz, badge_r, badge_r);
      SetRgba(sel_fg);
    } else {
      SetRgba(sp.badge_bg);
      DrawRoundedRectCorners(tx + inner_p, ty + inner_p, badge_sz, badge_sz, badge_r, badge_r);
      SetRgba(sp.icon_fg);
    }
    DrawVectorIcon(tx + inner_p + badge_sz / 2, ty + inner_p + badge_sz / 2, badge_sz * 54 / 100,
                   sp.glyph);

    // Subtle top-right active indicator dot when selected
    if (sel) {
      SetRgba(sel_fg);
      DrawCircle(tx + tile_w - inner_p - PixelsFromDp(4), ty + inner_p + PixelsFromDp(4),
                 std::max(3, PixelsFromDp(4)));
    }

    // Title & Subtitle anchored near bottom of tile
    const int avail_w = std::max(0, tile_w - inner_p * 2);
    const int sub_y = ty + tile_h - inner_p - char_height_;
    const int title_y = sub_y - menu_char_height_ - PixelsFromDp(2);

    SetRgba(sel ? sel_fg : (sp.is_danger ? t.danger : t.fg));
    gr_text(gr_menu_font(), tx + inner_p, title_y,
            TruncateLabel(sp.title, avail_w, menu_char_width_).c_str(), true);

    if (sel) {
      SetRgba({ sel_fg.r, sel_fg.g, sel_fg.b, 0xc8 });
    } else {
      SetRgba(t.muted);
    }
    gr_text(gr_sys_font(), tx + inner_p, sub_y,
            TruncateLabel(sp.sub, avail_w, char_width_).c_str(), false);
  }
  y += tile_h * 2 + grid_gap + PixelsFromDp(16);

  // 4. Quick Power Strip (Fastbootd | Bootloader | Power Off)
  SetRgba(t.dim);
  gr_text(gr_sys_font(), pad_x + PixelsFromDp(4), y, "QUICK POWER", true);
  y += char_height_ + PixelsFromDp(8);

  const int q_gap = PixelsFromDp(10);
  const int q_w = std::max(1, (content_w - q_gap * 2) / 3);
  const int q_h = std::max(char_height_ + PixelsFromDp(36), PixelsFromDp(64));
  const int q_r = PixelsFromDp(16);

  struct QuickSpec {
    const char* label;
    IconGlyph glyph;
    RgbaColor icon_fg;
    RgbaColor badge_bg;
  };
  const QuickSpec qspecs[3] = {
      { "Fastbootd", IconGlyph::FASTBOOT, t.warn, t.warn_soft },
      { "Bootloader", IconGlyph::BOOTLOADER, t.accent2, t.accent2_soft },
      { "Power Off", IconGlyph::POWER, t.danger, t.danger_soft },
  };

  for (int i = 0; i < 3; ++i) {
    const int qx = pad_x + i * (q_w + q_gap);
    quick_rects_[i] = { qx, y, q_w, q_h };

    SetRgba(t.surface);
    DrawRoundedRectCorners(qx, y, q_w, q_h, q_r, q_r);
    SetRgba(i == 2 ? t.danger_border : t.border);
    DrawRoundedBorder(qx, y, q_w, q_h, q_r, q_r, 1);

    const int icon_sz = PixelsFromDp(18);
    const int icon_cy = y + PixelsFromDp(20);
    SetRgba(qspecs[i].icon_fg);
    DrawVectorIcon(qx + q_w / 2, icon_cy, icon_sz, qspecs[i].glyph);

    const std::string lbl = TruncateLabel(qspecs[i].label, q_w - PixelsFromDp(10), char_width_);
    const int lw = static_cast<int>(lbl.size()) * char_width_;
    SetRgba(i == 2 ? t.danger : t.fg);
    gr_text(gr_sys_font(), qx + (q_w - lw) / 2, y + q_h - char_height_ - PixelsFromDp(10),
            lbl.c_str(), true);
  }
  y += q_h + PixelsFromDp(14);

  return y;
}

void ScreenRecoveryUI::DrawLogConsoleLocked(int top_y, bool tappable_logs) {
  const auto& t = ActiveTheme();
  const int pad_x = std::max(margin_width_ + PixelsFromDp(16), MenuItemPadding());
  const int bottom_y = ScreenHeight() - margin_height_ - PixelsFromDp(14);
  const int box_h = bottom_y - top_y;
  logs_btn_rect_ = {};

  if (box_h < char_height_ * 2 + PixelsFromDp(20)) {
    return;
  }

  const int box_w = std::max(0, ScreenWidth() - pad_x * 2);
  const int box_r = PixelsFromDp(16);
  SetRgba(t.term_bg);
  DrawRoundedRectCorners(pad_x, top_y, box_w, box_h, box_r, box_r);
  SetRgba(t.term_border);
  DrawRoundedBorder(pad_x, top_y, box_w, box_h, box_r, box_r, 1);

  if (tappable_logs) {
    logs_btn_rect_ = { pad_x, top_y, box_w, box_h };
  }

  // Console header bar
  const int hdr_pad = PixelsFromDp(12);
  const int hdr_y = top_y + PixelsFromDp(8);
  const int dot_r = std::max(3, PixelsFromDp(3));
  SetRgba(t.ok);
  DrawCircle(pad_x + hdr_pad + dot_r, hdr_y + char_height_ / 2, dot_r);

  SetRgba({ 0x94, 0xa3, 0xb8, 0xff });
  gr_text(gr_sys_font(), pad_x + hdr_pad + dot_r * 2 + PixelsFromDp(8), hdr_y,
          "RECOVERY CONSOLE", true);

  if (tappable_logs) {
    const char* hint = "LOGS >";
    const int hw = 6 * char_width_;
    SetRgba(t.accent);
    gr_text(gr_sys_font(), pad_x + box_w - hdr_pad - hw, hdr_y, hint, true);
  }

  const int sep_y = hdr_y + char_height_ + PixelsFromDp(6);
  SetRgba({ 0xff, 0xff, 0xff, 0x16 });
  gr_fill(pad_x + hdr_pad, sep_y, pad_x + box_w - hdr_pad, sep_y + 1);

  // Render recent non-empty log lines inside the dark console
  const int log_top = sep_y + PixelsFromDp(6);
  const int log_bot = top_y + box_h - PixelsFromDp(8);
  const int line_h = char_height_ + 2;
  const int max_lines = (log_bot - log_top) / std::max(1, line_h);
  if (max_lines <= 0 || text_ == nullptr || text_rows_ == 0) return;

  const auto lines = RecentLogLinesLocked(static_cast<size_t>(max_lines), true /* skip_empty */);

  const int avail_w = std::max(0, box_w - hdr_pad * 2);
  if (lines.empty()) {
    SetRgba({ 0x64, 0x74, 0x8b, 0xff });
    gr_text(gr_sys_font(), pad_x + hdr_pad, log_top,
            TruncateLabel("ZeroOne Recovery ready. Tap or use Vol+/- & Power.", avail_w,
                          char_width_)
                .c_str(),
            false);
    return;
  }

  // Newest rows at the bottom; drop the oldest rows that don't fit.
  std::vector<std::pair<std::string, RgbaColor>> rows;
  for (auto line = lines.rbegin(); line != lines.rend(); ++line) {
    for (const auto& r : line->rows) rows.emplace_back(r, line->color);
  }
  if (static_cast<int>(rows.size()) > max_lines) {
    rows.erase(rows.begin(), rows.end() - max_lines);
  }
  int ly = log_top;
  for (const auto& [text, color] : rows) {
    SetRgba(color);
    gr_text(gr_sys_font(), pad_x + hdr_pad, ly,
            TruncateLabel(text, avail_w, char_width_).c_str(), false);
    ly += line_h;
  }
}

// Redraws everything on the screen. Does not flip pages. Should only be called with updateMutex
// locked.
void ScreenRecoveryUI::draw_screen_locked() {
  if (!show_text) {
    draw_background_locked();
    draw_foreground_locked();
    return;
  }

  const auto& t = ActiveTheme();
  SetRgba(t.bg);
  gr_clear();

  draw_menu_and_text_buffer_locked(GetMenuHelpMessage());
  draw_battery_capacity_locked();
}

// Draws the menu and text buffer on the screen. Should only be called with updateMutex locked.
void ScreenRecoveryUI::draw_menu_and_text_buffer_locked(
    const std::vector<std::string>& help_message) {
  const auto& t = ActiveTheme();
  int y = margin_height_ + PixelsFromDp(14);
  const int pad_x = std::max(margin_width_ + PixelsFromDp(16), MenuItemPadding());

  if (menu_) {
    y += DrawTopBarLocked(y);
    y += DrawBrandHeaderLocked(y);

    if (IsBentoHomeLocked()) {
      y = DrawBentoHomeLocked(y);
      y = DrawInstallCardLocked(y);
      DrawLogConsoleLocked(y, true /* tappable_logs */);
      return;
    }

    // Fastbootd info card (device, bootloader, serial, secure boot)
    if (fastbootd_logo_enabled_ && !title_lines_.empty()) {
      const int card_w = std::max(0, ScreenWidth() - pad_x * 2);
      const int card_pad = PixelsFromDp(12);
      const int card_h =
          static_cast<int>(title_lines_.size()) * (char_height_ + 4) + card_pad * 2;
      const int card_r = PixelsFromDp(16);

      SetRgba(t.surface);
      DrawRoundedRectCorners(pad_x, y, card_w, card_h, card_r, card_r);
      SetRgba(t.border);
      DrawRoundedBorder(pad_x, y, card_w, card_h, card_r, card_r, 1);

      const int strip_w = std::max(4, PixelsFromDp(3));
      SetRgba(t.warn);
      DrawRoundedRectCorners(pad_x + card_pad, y + card_pad, strip_w,
                             std::max(4, card_h - card_pad * 2), strip_w / 2, strip_w / 2);

      int ty_info = y + card_pad;
      const int tx_info = pad_x + card_pad + strip_w + PixelsFromDp(10);
      const int avail_w = std::max(0, pad_x + card_w - card_pad - tx_info);
      for (size_t ti = 0; ti < title_lines_.size(); ++ti) {
        SetRgba(ti == 0 ? t.fg : t.muted);
        gr_text(gr_sys_font(), tx_info, ty_info,
                TruncateLabel(title_lines_[ti], avail_w, char_width_).c_str(), ti == 0);
        ty_info += char_height_ + 4;
      }
      y += card_h + PixelsFromDp(10);
    }

    // Sub-menu extra header lines / warning banner
    if (menu_->IsTextMenu() && !menu_->IsMain()) {
      const auto& hdrs = menu_->Headers();
      bool is_warning = false;
      for (const auto& h : hdrs) {
        if (ContainsCaseInsensitive(h, "cannot be undone") ||
            ContainsCaseInsensitive(h, "can not be undone") ||
            ContainsCaseInsensitive(h, "warning") ||
            ContainsCaseInsensitive(h, "erases all data") ||
            ContainsCaseInsensitive(h, "unencrypted")) {
          is_warning = true;
          break;
        }
      }

      if (is_warning) {
        const int card_w = std::max(0, ScreenWidth() - pad_x * 2);
        const int card_pad = PixelsFromDp(12);
        const int icon_sz = PixelsFromDp(22);
        const int text_x = pad_x + card_pad + icon_sz + PixelsFromDp(10);
        const int avail_w = std::max(char_width_, pad_x + card_w - card_pad - text_x);
        const size_t cols = static_cast<size_t>(std::max(1, avail_w / std::max(1, char_width_)));

        std::vector<std::string> wrapped;
        for (const auto& line : hdrs) {
          std::string clean = TrimLeadingWhitespace(line);
          if (clean.empty()) continue;
          size_t pos = 0;
          while (pos < clean.size()) {
            std::string chunk = clean.substr(pos, cols);
            if (pos + cols < clean.size()) {
              size_t sp = chunk.find_last_of(" \t");
              if (sp != std::string::npos && sp > 0) {
                chunk.resize(sp);
                pos += sp + 1;
              } else {
                pos += cols;
              }
            } else {
              pos += chunk.size();
            }
            wrapped.push_back(chunk);
          }
        }

        const int card_h = std::max(icon_sz + card_pad * 2,
                                    static_cast<int>(wrapped.size()) * (char_height_ + 4) +
                                        card_pad * 2);
        const int card_r = PixelsFromDp(16);
        SetRgba(t.danger_soft);
        DrawRoundedRectCorners(pad_x, y, card_w, card_h, card_r, card_r);
        SetRgba(t.danger_border);
        DrawRoundedBorder(pad_x, y, card_w, card_h, card_r, card_r, 1);

        SetRgba(t.danger);
        DrawVectorIcon(pad_x + card_pad + icon_sz / 2, y + card_pad + icon_sz / 2, icon_sz,
                       IconGlyph::WARN);

        int wy = y + card_pad;
        for (size_t wi = 0; wi < wrapped.size(); ++wi) {
          SetRgba(wi == 0 ? t.danger : t.fg);
          gr_text(gr_sys_font(), text_x, wy, wrapped[wi].c_str(), wi == 0);
          wy += char_height_ + 4;
        }
        y += card_h + PixelsFromDp(6);
      } else if (hdrs.size() > 1) {
        std::vector<std::string> sub_hdrs(hdrs.begin() + 1, hdrs.end());
        SetRgba(t.muted);
        y += DrawWrappedTextLines(pad_x, y, sub_hdrs);
      }
    } else if (!menu_->IsTextMenu()) {
      y += menu_->DrawHeader(margin_width_ + kMenuIndent, y);
    }

    menu_start_y_ = y + 12;
    int reserved = margin_height_ + PixelsFromDp(14);
    if (!help_message.empty()) {
      reserved += MenuItemPadding() + static_cast<int>(help_message.size()) * (char_height_ + 4);
    }
    menu_->SetMenuHeight(std::max(0, ScreenHeight() - menu_start_y_ - reserved));
    y += menu_->DrawItems(margin_width_ + kMenuIndent, y, ScreenWidth(), IsLongPress());
    if (!help_message.empty()) {
      y += MenuItemPadding();
      SetColor(UIElement::INFO);
      y += DrawTextLines(pad_x, y, help_message);
    }

    // Show live dark console below sub-menu if room remains
    DrawLogConsoleLocked(y + PixelsFromDp(10), false /* tappable_logs */);
    return;
  }

  // Full-screen log / file viewer mode (menu_ == nullptr)
  y = DrawInstallCardLocked(y);
  const int hdr_h = std::max(char_height_ + PixelsFromDp(16), PixelsFromDp(36));
  const int card_w = std::max(0, ScreenWidth() - pad_x * 2);
  SetRgba(t.term_bg);
  DrawRoundedRectCorners(pad_x, y, card_w, ScreenHeight() - margin_height_ - PixelsFromDp(14) - y,
                         PixelsFromDp(16), PixelsFromDp(16));
  SetRgba(t.term_border);
  DrawRoundedBorder(pad_x, y, card_w, ScreenHeight() - margin_height_ - PixelsFromDp(14) - y,
                    PixelsFromDp(16), PixelsFromDp(16), 1);

  SetRgba(t.accent);
  gr_text(gr_sys_font(), pad_x + PixelsFromDp(12), y + (hdr_h - char_height_) / 2,
          TruncateLabel("RECOVERY LOG  (Vol+/- scroll | Power exit)",
                        card_w - PixelsFromDp(24), char_width_)
              .c_str(),
          true);
  SetRgba({ 0xff, 0xff, 0xff, 0x18 });
  gr_fill(pad_x + PixelsFromDp(12), y + hdr_h, pad_x + card_w - PixelsFromDp(12), y + hdr_h + 1);
  y += hdr_h + PixelsFromDp(6);

  // Display from the bottom up inside the log container. A wrapped line keeps one color.
  const int text_x = pad_x + PixelsFromDp(12);
  int ty = ScreenHeight() - margin_height_ - PixelsFromDp(20) - char_height_;
  const size_t fit_rows = ty >= y ? static_cast<size_t>((ty - y) / char_height_ + 1) : 0;
  for (const auto& line : RecentLogLinesLocked(fit_rows, false /* skip_empty */)) {
    SetRgba(line.color);
    for (auto it = line.rows.rbegin(); it != line.rows.rend() && ty >= y; ++it) {
      gr_text(gr_sys_font(), text_x, ty, it->c_str(), false);
      ty -= char_height_;
    }
  }
}

float ScreenRecoveryUI::OverallProgressLocked() const {
  return std::clamp(progressScopeStart + progress * progressScopeSize, 0.0f, 1.0f);
}

int ScreenRecoveryUI::DrawInstallCardLocked(int y) {
  if (install_state_ == InstallState::NONE) return y;

  const auto& t = ActiveTheme();
  const int pad_x = std::max(margin_width_ + PixelsFromDp(16), MenuItemPadding());
  const int card_w = std::max(0, ScreenWidth() - pad_x * 2);
  const int inner = PixelsFromDp(14);
  const int text_w = std::max(0, card_w - inner * 2);
  const size_t cols = static_cast<size_t>(std::max(1, text_w / std::max(1, char_width_)));
  const int line_h = char_height_ + PixelsFromDp(4);
  const int bar_h = std::max(PixelsFromDp(8), 10);

  RgbaColor tone = t.accent;
  RgbaColor detail_color = t.muted;
  const char* title = "INSTALLING";
  if (install_state_ == InstallState::SUCCESS) {
    tone = t.ok;
    title = "INSTALL COMPLETE";
  } else if (install_state_ == InstallState::FAILED) {
    tone = t.danger;
    detail_color = t.danger;
    title = "INSTALL FAILED";
  }

  std::vector<std::string> detail;
  if (!install_detail_.empty()) {
    detail = WrapText(install_detail_, cols);
    if (detail.size() > 4) {
      detail.resize(4);
      detail.back() = TruncateLabel(detail.back() + "....", text_w, char_width_);
    }
  }

  const int card_h = inner + line_h + PixelsFromDp(6) + bar_h + PixelsFromDp(10) +
                     static_cast<int>(detail.size()) * line_h + line_h + inner;
  const int radius = PixelsFromDp(16);

  SetRgba(t.surface);
  DrawRoundedRectCorners(pad_x, y, card_w, card_h, radius, radius);
  SetRgba(install_state_ == InstallState::FAILED ? t.danger_border : t.accent_border);
  if (install_state_ == InstallState::SUCCESS) SetRgba(t.ok);
  DrawRoundedBorder(pad_x, y, card_w, card_h, radius, radius, 1);

  int cy = y + inner;
  const int x = pad_x + inner;

  // Title, and the percentage on the right when the progress is known.
  SetRgba(tone);
  gr_text(gr_sys_font(), x, cy, title, true);
  const bool known = progressBarType == DETERMINATE || install_state_ == InstallState::SUCCESS;
  const float p = install_state_ == InstallState::SUCCESS ? 1.0f : OverallProgressLocked();
  if (known) {
    std::string pct = android::base::StringPrintf("%d%%", static_cast<int>(p * 100.0f));
    const int pct_w = static_cast<int>(pct.size()) * char_width_;
    gr_text(gr_sys_font(), pad_x + card_w - inner - pct_w, cy, pct.c_str(), true);
  }
  cy += line_h + PixelsFromDp(6);

  // Bar
  SetRgba(t.surface2);
  DrawRoundedRectCorners(x, cy, text_w, bar_h, bar_h / 2, bar_h / 2);
  if (known) {
    const int pos = static_cast<int>(p * text_w);
    if (pos > 0) {
      const int fill_w = std::min(std::max(bar_h, pos), text_w);
      const int fill_x = rtl_locale_ ? (x + text_w - fill_w) : x;
      SetRgba(tone);
      DrawRoundedRectCorners(fill_x, cy, fill_w, bar_h, bar_h / 2, bar_h / 2);
    }
  }
  cy += bar_h + PixelsFromDp(10);

  // Running step, or why the install failed
  SetRgba(detail_color);
  for (const auto& line : detail) {
    gr_text(gr_sys_font(), x, cy, line.c_str(), false);
    cy += line_h;
  }

  // Elapsed time; the dots show the installer is alive while the progress is unknown.
  const double end = install_end_time_ > 0 ? install_end_time_ : now();
  const int elapsed = std::max(0, static_cast<int>(end - install_start_time_));
  std::string footer = android::base::StringPrintf("Elapsed %02d:%02d", elapsed / 60, elapsed % 60);
  if (install_state_ == InstallState::RUNNING && !known) {
    footer += "  Working" + std::string(1 + elapsed % 3, '.');
  }
  SetRgba(t.dim);
  gr_text(gr_sys_font(), x, cy, footer.c_str(), false);

  return y + card_h + PixelsFromDp(10);
}

void ScreenRecoveryUI::SetInstallStatus(InstallState state, const std::string& detail) {
  std::lock_guard<std::mutex> lg(updateMutex);
  if (state == InstallState::RUNNING && install_state_ != InstallState::RUNNING) {
    install_start_time_ = now();
    install_end_time_ = 0;
  } else if (state != InstallState::RUNNING && install_state_ == InstallState::RUNNING) {
    install_end_time_ = now();
  }
  install_state_ = state;
  install_detail_ = detail;
  install_drawn_second_ = -1;
  update_screen_locked();
}

// Draws the battery capacity pill in the top-right status bar.
// Should only be called with updateMutex locked.
void ScreenRecoveryUI::draw_battery_capacity_locked() {
  if (is_battery_less || batt_capacity_ < 0 || !menu_) return;

  const auto& t = ActiveTheme();
  std::string batt_text = std::to_string(batt_capacity_) + '%';
  if (charging_) batt_text.push_back('+');

  UIElement colorElement = UIElement::BATTERY_HIGH;
  if (batt_capacity_ < 25)
    colorElement = UIElement::BATTERY_CRITICAL;
  else if (batt_capacity_ < 50)
    colorElement = UIElement::BATTERY_LOW;
  else if (batt_capacity_ < 75)
    colorElement = UIElement::BATTERY_MEDIUM;

  const int pad_x = std::max(margin_width_ + PixelsFromDp(16), MenuItemPadding());
  const int pill_h = (top_bar_h_ > 0) ? top_bar_h_ : std::max(char_height_ + PixelsFromDp(10),
                                                              PixelsFromDp(30));
  const int pill_y = (top_bar_y_ > 0) ? top_bar_y_ : (margin_height_ + PixelsFromDp(14));
  const int pill_r = pill_h / 2;

  const int inner_pad = PixelsFromDp(10);
  const int batt_w = PixelsFromDp(20);
  const int batt_h = std::max(PixelsFromDp(11), char_height_ / 2);
  const int nub_w = std::max(2, PixelsFromDp(2));
  const int text_w = static_cast<int>(batt_text.size()) * char_width_;
  const int pill_w = inner_pad + text_w + PixelsFromDp(8) + batt_w + nub_w + inner_pad;
  const int pill_x = ScreenWidth() - pad_x - pill_w;

  SetRgba(t.surface);
  DrawRoundedRectCorners(pill_x, pill_y, pill_w, pill_h, pill_r, pill_r);
  SetRgba(t.border);
  DrawRoundedBorder(pill_x, pill_y, pill_w, pill_h, pill_r, pill_r, 1);

  // Percentage text
  SetColor(colorElement);
  gr_text(gr_sys_font(), pill_x + inner_pad, pill_y + (pill_h - char_height_) / 2,
          batt_text.c_str(), true);

  // Horizontal modern battery glyph
  const int bx = pill_x + inner_pad + text_w + PixelsFromDp(8);
  const int by = pill_y + (pill_h - batt_h) / 2;
  const int br = std::max(2, PixelsFromDp(3));
  DrawRoundedBorder(bx, by, batt_w, batt_h, br, br, std::max(1, PixelsFromDp(1)));
  // Nub
  gr_fill(bx + batt_w, by + batt_h / 4, bx + batt_w + nub_w, by + batt_h - batt_h / 4);
  // Fill level
  const int fill_pad = std::max(2, PixelsFromDp(2));
  const int inner_bw = std::max(0, batt_w - fill_pad * 2);
  const int inner_bh = std::max(1, batt_h - fill_pad * 2);
  const int level_w = inner_bw * std::clamp(batt_capacity_, 0, 100) / 100;
  if (level_w > 0) {
    DrawRoundedRectCorners(bx + fill_pad, by + fill_pad, level_w, inner_bh, 1, 1);
  }
}

// Redraw everything on the screen and flip the screen (make it visible).
// Should only be called with updateMutex locked.
void ScreenRecoveryUI::update_screen_locked() {
  draw_screen_locked();
  gr_flip();
}

// Updates only the progress bar, if possible, otherwise redraws the screen.
// Should only be called with updateMutex locked.
void ScreenRecoveryUI::update_progress_locked() {
  if (show_text || !pagesIdentical) {
    draw_screen_locked();  // Must redraw the whole screen
    pagesIdentical = true;
  } else {
    draw_foreground_locked();  // Draw only the progress bar and overlays
  }
  gr_flip();
}

void ScreenRecoveryUI::BattMonitorThreadLoop() {
  using aidl::android::hardware::health::BatteryStatus;
  using android::hardware::health::InitHealthdConfig;

  auto config = std::make_unique<healthd_config>();
  InitHealthdConfig(config.get());

  auto batt_monitor = std::make_unique<android::BatteryMonitor>();
  batt_monitor->init(config.get());

  bool is_first_call = true;

  while (!batt_monitor_thread_stopped_) {
    bool redraw = false;
    {
      std::lock_guard<std::mutex> lg(updateMutex);

      auto charge_status = static_cast<BatteryStatus>(batt_monitor->getChargeStatus());
      // Treat unknown status as on charger.
      bool charging = (charge_status != BatteryStatus::DISCHARGING &&
                       charge_status != BatteryStatus::NOT_CHARGING &&
                       charge_status != BatteryStatus::FULL);
      if (charging_ != charging) {
        charging_ = charging;
        redraw = true;
      }

      android::BatteryProperty prop;
      android::base::Timer t;
      android::status_t status;
      while (t.duration() < 5s) {
        status = batt_monitor->getProperty(android::BATTERY_PROP_CAPACITY, &prop);
        if (status == android::OK || !is_first_call) {
          break;
        }

        LOG(WARNING) << "Trying again for reinitializing battery info";
        if (redraw) update_screen_locked();
        batt_monitor->init(config.get());
        std::this_thread::sleep_for(100ms);
      }
      is_first_call = false;

      // If we can't read battery percentage, hide the icon instead of drawing a fake level.
      // The startup retry above covers drivers that are not ready yet; give up after that.
      if (status != android::OK) {
        LOG(WARNING) << "Can't read battery percentage";
        if (batt_capacity_ != -1) {
          batt_capacity_ = -1;
          redraw = true;
        }
        if (redraw) update_screen_locked();
        return;
      }

      int32_t batt_capacity = static_cast<int32_t>(prop.valueInt64);
      if (batt_capacity_ != batt_capacity) {
        batt_capacity_ = batt_capacity;
        redraw = true;
      }

      if (redraw) update_screen_locked();
    }
    std::this_thread::sleep_for(5s);
  }
}

void ScreenRecoveryUI::ProgressThreadLoop() {
  double interval = 1.0 / animation_fps_;
  while (!progress_thread_stopped_) {
    double start = now();
    bool redraw = false;
    {
      std::lock_guard<std::mutex> lg(updateMutex);

      // update the installation animation, if active
      // skip this if we have a text overlay (too expensive to update)
      if ((current_icon_ == INSTALLING_UPDATE || current_icon_ == ERASING) && !show_text) {
        if (!intro_done_) {
          if (current_frame_ == intro_frames_.size() - 1) {
            intro_done_ = true;
            current_frame_ = 0;
          } else {
            ++current_frame_;
          }
        } else {
          current_frame_ = (current_frame_ + 1) % loop_frames_.size();
        }

        redraw = true;
      }

      // refresh the install card's elapsed time once a second
      if (show_text && install_state_ == InstallState::RUNNING) {
        const int second = static_cast<int>(now() - install_start_time_);
        if (second != install_drawn_second_) {
          install_drawn_second_ = second;
          redraw = true;
        }
      }

      // move the progress bar forward on timed intervals, if configured
      int duration = progressScopeDuration;
      if (progressBarType == DETERMINATE && duration > 0) {
        double elapsed = now() - progressScopeTime;
        float p = 1.0 * elapsed / duration;
        if (p > 1.0) p = 1.0;
        if (p > progress) {
          progress = p;
          redraw = true;
        }
      }

      if (redraw) update_progress_locked();
    }

    double end = now();
    // minimum of 20ms delay between frames
    double delay = interval - (end - start);
    if (delay < 0.02) delay = 0.02;
    usleep(static_cast<useconds_t>(delay * 1000000));
  }
}

std::unique_ptr<GRSurface> ScreenRecoveryUI::LoadBitmap(const std::string& filename) {
  GRSurface* surface;
  if (auto result = res_create_display_surface(filename.c_str(), &surface); result < 0) {
    LOG(ERROR) << "Failed to load bitmap " << filename << " (error " << result << ")";
    return nullptr;
  }
  return std::unique_ptr<GRSurface>(surface);
}

std::unique_ptr<GRSurface> ScreenRecoveryUI::LoadLocalizedBitmap(const std::string& filename) {
  GRSurface* surface;
  auto result = res_create_localized_alpha_surface(filename.c_str(), locale_.c_str(), &surface);
  if (result == 0) {
    return std::unique_ptr<GRSurface>(surface);
  }

  result = res_create_localized_alpha_surface(filename.c_str(), DEFAULT_LOCALE, &surface);
  if (result == 0) {
    return std::unique_ptr<GRSurface>(surface);
  }

  return nullptr;
}

static char** Alloc2d(size_t rows, size_t cols) {
  char** result = new char*[rows];
  for (size_t i = 0; i < rows; ++i) {
    result[i] = new char[cols];
    memset(result[i], 0, cols);
  }
  return result;
}

// Choose the right background string to display during update.
void ScreenRecoveryUI::SetSystemUpdateText(bool security_update) {
  if (security_update) {
    installing_text_ = LoadLocalizedBitmap("installing_security_text");
  } else {
    installing_text_ = LoadLocalizedBitmap("installing_text");
  }
  Redraw();
}

bool ScreenRecoveryUI::InitTextParams() {
  // gr_init() would return successfully on font initialization failure.
  if (gr_sys_font() == nullptr) {
    return false;
  }
  gr_font_size(gr_sys_font(), &char_width_, &char_height_);
  gr_font_size(gr_menu_font(), &menu_char_width_, &menu_char_height_);
  text_rows_ = (ScreenHeight() - margin_height_ * 2) / char_height_;
  // Log rows are as wide as the log views (console and full-screen log), so a long line wraps
  // once, at a word boundary, instead of being cut off by the view.
  const int pad_x = std::max(margin_width_ + PixelsFromDp(16), MenuItemPadding());
  const int view_w = ScreenWidth() - pad_x * 2 - PixelsFromDp(24);
  text_cols_ = std::max(20, view_w / std::max(1, char_width_));
  return true;
}

bool ScreenRecoveryUI::LoadWipeDataMenuText() {
  // Ignores the errors since the member variables will stay as nullptr.
  cancel_wipe_data_text_ = LoadLocalizedBitmap("cancel_wipe_data_text");
  factory_data_reset_text_ = LoadLocalizedBitmap("factory_data_reset_text");
  try_again_text_ = LoadLocalizedBitmap("try_again_text");
  wipe_data_confirmation_text_ = LoadLocalizedBitmap("wipe_data_confirmation_text");
  wipe_data_menu_header_text_ = LoadLocalizedBitmap("wipe_data_menu_header_text");
  return true;
}

static bool InitGraphics() {
  // Default timeout is 5 seconds, same as init wait for file
  // 10ms increments
  const unsigned timeout =
      android::base::GetIntProperty("ro.recovery.ui.graphics_timeout_ms", 5000) / 10;
  for (auto retry = timeout; retry > 0; --retry) {
    if (gr_init() == 0) {
      if (retry < timeout) {
        // Log message like init wait for file completion log for consistency.
        LOG(WARNING) << "wait for 'graphics' took " << ((timeout - retry) * 10) << "ms";
      }
      return true;
    }
    std::this_thread::sleep_for(10ms);
  }
  // Log message like init wait for file timeout log for consistency.
  LOG(ERROR) << "timeout wait for 'graphics' took " << (timeout * 10) << "ms";
  return false;
}

bool ScreenRecoveryUI::Init(const std::string& locale) {
  RecoveryUI::Init(locale);

  if (!InitGraphics()) {
    return false;
  }
  is_graphics_available = true;

  if (!InitTextParams()) {
    return false;
  }
  menu_draw_funcs_ = std::make_unique<MenuDrawFunctions>(*this);

  if (blank_unblank_on_init_) {
    gr_fb_blank(true);
    gr_fb_blank(false);
  }

  // Are we portrait or landscape?
  layout_ = (gr_fb_width() > gr_fb_height()) ? LANDSCAPE : PORTRAIT;
  // Are we the large variant of our base layout?
  if (gr_fb_height() > PixelsFromDp(800)) ++layout_;

  text_ = Alloc2d(text_rows_, text_cols_ + 1);
  file_viewer_text_ = Alloc2d(text_rows_, text_cols_ + 1);
  main_text_cont_.assign(text_rows_, false);
  file_viewer_text_cont_.assign(text_rows_, false);
  text_cont_ = &main_text_cont_;

  text_col_ = text_row_ = 0;

  // Set up the locale info.
  SetLocale(locale);
  LoadThemePreference();

  error_icon_ = LoadBitmap("icon_error");

  progress_bar_empty_ = LoadBitmap("progress_empty");
  progress_bar_fill_ = LoadBitmap("progress_fill");
  stage_marker_empty_ = LoadBitmap("stage_empty");
  stage_marker_fill_ = LoadBitmap("stage_fill");

  erasing_text_ = LoadLocalizedBitmap("erasing_text");
  no_command_text_ = LoadLocalizedBitmap("no_command_text");
  error_text_ = LoadLocalizedBitmap("error_text");

  back_icon_ = LoadBitmap("ic_back");
  back_icon_sel_ = LoadBitmap("ic_back_sel");
  if (android::base::GetBoolProperty("ro.boot.dynamic_partitions", false) ||
      android::base::GetBoolProperty("ro.fastbootd.available", true)) {
    lineage_logo_ = LoadBitmap("logo_image_switch");
    fastbootd_logo_ = LoadBitmap("fastbootd");
  } else {
    lineage_logo_ = LoadBitmap("logo_image");
  }

  // Background text for "installing_update" could be "installing update" or
  // "installing security update". It will be set after Init() according to the commands in BCB.
  installing_text_.reset();

  LoadWipeDataMenuText();

  LoadAnimation();

  is_battery_less = android::base::GetBoolProperty("ro.recovery.batteryless", false);
  if (!is_battery_less)
    // Keep the battery capacity updated.
    batt_monitor_thread_ = std::thread(&ScreenRecoveryUI::BattMonitorThreadLoop, this);

  // Keep the progress bar updated, even when the process is otherwise busy.
  progress_thread_ = std::thread(&ScreenRecoveryUI::ProgressThreadLoop, this);

  // set the callback for hall sensor event
  (void)ev_sync_sw_state([this](auto&& a, auto&& b) { return this->SetSwCallback(a, b);});

  return true;
}

std::string ScreenRecoveryUI::GetLocale() const {
  return locale_;
}

void ScreenRecoveryUI::LoadAnimation() {
  std::unique_ptr<DIR, decltype(&closedir)> dir(opendir(Paths::Get().resource_dir().c_str()),
                                                closedir);
  dirent* de;
  std::vector<std::string> intro_frame_names;
  std::vector<std::string> loop_frame_names;

  while ((de = readdir(dir.get())) != nullptr) {
    int value, num_chars;
    if (sscanf(de->d_name, "intro%d%n.png", &value, &num_chars) == 1) {
      intro_frame_names.emplace_back(de->d_name, num_chars);
    } else if (sscanf(de->d_name, "loop%d%n.png", &value, &num_chars) == 1) {
      loop_frame_names.emplace_back(de->d_name, num_chars);
    }
  }

  size_t intro_frames = intro_frame_names.size();
  size_t loop_frames = loop_frame_names.size();

  // It's okay to not have an intro.
  if (intro_frames == 0) intro_done_ = true;
  // But you must have an animation.
  if (loop_frames == 0) abort();

  std::sort(intro_frame_names.begin(), intro_frame_names.end());
  std::sort(loop_frame_names.begin(), loop_frame_names.end());

  intro_frames_.clear();
  intro_frames_.reserve(intro_frames);
  for (const auto& frame_name : intro_frame_names) {
    intro_frames_.emplace_back(LoadBitmap(frame_name));
  }

  loop_frames_.clear();
  loop_frames_.reserve(loop_frames);
  for (const auto& frame_name : loop_frame_names) {
    loop_frames_.emplace_back(LoadBitmap(frame_name));
  }
}

void ScreenRecoveryUI::SetBackground(Icon icon) {
  std::lock_guard<std::mutex> lg(updateMutex);

  current_icon_ = icon;
  update_screen_locked();
}

void ScreenRecoveryUI::SetProgressType(ProgressType type) {
  std::lock_guard<std::mutex> lg(updateMutex);
  if (progressBarType != type) {
    progressBarType = type;
  }
  progressScopeStart = 0;
  progressScopeSize = 0;
  progress = 0;
  update_progress_locked();
}

void ScreenRecoveryUI::ShowProgress(float portion, float seconds) {
  std::lock_guard<std::mutex> lg(updateMutex);
  progressBarType = DETERMINATE;
  progressScopeStart += progressScopeSize;
  progressScopeSize = portion;
  progressScopeTime = now();
  progressScopeDuration = seconds;
  progress = 0;
  update_progress_locked();
}

void ScreenRecoveryUI::SetProgress(float fraction) {
  std::lock_guard<std::mutex> lg(updateMutex);
  if (fraction < 0.0) fraction = 0.0;
  if (fraction > 1.0) fraction = 1.0;
  if (progressBarType == DETERMINATE && fraction > progress) {
    // Skip updates that don't change the shown percentage (0.1% steps).
    float scale = 1000.0f * progressScopeSize;
    if ((int)(progress * scale) != (int)(fraction * scale)) {
      progress = fraction;
      update_progress_locked();
    }
  }
}

void ScreenRecoveryUI::SetStage(int current, int max) {
  std::lock_guard<std::mutex> lg(updateMutex);
  stage = current;
  max_stage = max;
}

void ScreenRecoveryUI::PrintV(const char* fmt, bool copy_to_stdout, va_list ap) {
  std::string str;
  android::base::StringAppendV(&str, fmt, ap);

  if (copy_to_stdout) {
    fputs(str.c_str(), stdout);
  }

  std::lock_guard<std::mutex> lg(updateMutex);
  if (text_rows_ > 0 && text_cols_ > 0) {
    for (const char* ptr = str.c_str(); *ptr != '\0'; ++ptr) {
      if (*ptr == '\n') {
        text_[text_row_][text_col_] = '\0';
        NewTextRowLocked(false);
        continue;
      }
      if (text_col_ >= text_cols_) {
        // Wrap at the last space of the full row when there is one in its second half, and
        // carry the partial word over to the new row.
        char* row = text_[text_row_];
        row[text_col_] = '\0';
        std::string carry;
        size_t space = text_col_;
        while (space > text_cols_ / 2 && row[space - 1] != ' ') --space;
        if (space > text_cols_ / 2) {
          carry = row + space;
          row[space - 1] = '\0';
        }
        NewTextRowLocked(true);
        memcpy(text_[text_row_], carry.data(), carry.size());
        text_col_ = carry.size();
      }
      text_[text_row_][text_col_++] = *ptr;
    }
    text_[text_row_][text_col_] = '\0';
    update_screen_locked();
  }
}

void ScreenRecoveryUI::NewTextRowLocked(bool continuation) {
  text_col_ = 0;
  text_row_ = (text_row_ + 1) % text_rows_;
  text_[text_row_][0] = '\0';
  if (text_cont_ != nullptr && text_row_ < text_cont_->size()) {
    (*text_cont_)[text_row_] = continuation;
  }
}

std::vector<ScreenRecoveryUI::LogLine> ScreenRecoveryUI::RecentLogLinesLocked(
    size_t max_rows, bool skip_empty) const {
  const auto& t = ActiveTheme();
  std::vector<LogLine> lines;
  if (text_ == nullptr || text_rows_ == 0) return lines;

  size_t rows_taken = 0;
  int row = static_cast<int>(text_row_);
  std::vector<std::string> pending;  // rows of the line being collected, oldest first
  for (size_t scanned = 0; scanned < text_rows_ && rows_taken < max_rows; ++scanned) {
    pending.insert(pending.begin(), text_[row] != nullptr ? text_[row] : "");
    const bool continuation = text_cont_ != nullptr && static_cast<size_t>(row) < text_cont_->size() &&
                              (*text_cont_)[row];
    if (!continuation || scanned + 1 == text_rows_) {
      const std::string joined = android::base::Join(pending, "");
      if (!(skip_empty && joined.empty())) {
        LogLine line;
        line.rows = std::move(pending);
        if (android::base::StartsWith(joined, "What to do:")) {
          line.color = t.warn;
        } else if (android::base::StartsWith(joined, "E:") ||
                   ContainsCaseInsensitive(joined, "error") ||
                   ContainsCaseInsensitive(joined, "failed")) {
          line.color = { 0xfb, 0x71, 0x85, 0xff };
        } else if (ContainsCaseInsensitive(joined, "complete") ||
                   ContainsCaseInsensitive(joined, "done") ||
                   ContainsCaseInsensitive(joined, "success")) {
          line.color = { 0x34, 0xd3, 0x99, 0xff };
        } else {
          line.color = t.term_fg;
        }
        rows_taken += line.rows.size();
        lines.push_back(std::move(line));
      }
      pending.clear();
    }
    --row;
    if (row < 0) row = static_cast<int>(text_rows_) - 1;
  }
  return lines;
}

void ScreenRecoveryUI::Print(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  PrintV(fmt, true, ap);
  va_end(ap);
}

void ScreenRecoveryUI::PrintOnScreenOnly(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  PrintV(fmt, false, ap);
  va_end(ap);
}

void ScreenRecoveryUI::PutChar(char ch) {
  std::lock_guard<std::mutex> lg(updateMutex);
  if (ch != '\n') text_[text_row_][text_col_++] = ch;
  if (ch == '\n' || text_col_ >= text_cols_) {
    text_col_ = 0;
    ++text_row_;
  }
}

void ScreenRecoveryUI::ClearText() {
  std::lock_guard<std::mutex> lg(updateMutex);
  text_col_ = 0;
  text_row_ = 0;
  for (size_t i = 0; i < text_rows_; ++i) {
    memset(text_[i], 0, text_cols_ + 1);
  }
  if (text_cont_ != nullptr) std::fill(text_cont_->begin(), text_cont_->end(), false);
}

void ScreenRecoveryUI::ShowFile(FILE* fp) {
  std::vector<off_t> offsets;
  offsets.push_back(ftello(fp));
  ClearText();

  struct stat sb;
  fstat(fileno(fp), &sb);

  bool show_prompt = false;
  while (true) {
    if (show_prompt) {
      PrintOnScreenOnly("--(%d%% of %d bytes)--",
                        static_cast<int>(100 * (double(ftello(fp)) / double(sb.st_size))),
                        static_cast<int>(sb.st_size));
      Redraw();
      while (show_prompt) {
        show_prompt = false;
        InputEvent evt = WaitInputEvent();
        if (evt.type() == EventType::EXTRA) {
          if (evt.key() == static_cast<int>(KeyError::INTERRUPTED)) {
            return;
          }
        }
        if (evt.type() != EventType::KEY) {
          show_prompt = true;
          continue;
        }
        if (evt.key() == KEY_POWER || evt.key() == KEY_ENTER || evt.key() == KEY_BACKSPACE ||
            evt.key() == KEY_BACK || evt.key() == KEY_HOMEPAGE ||
            evt.key() == KEY_ESC || evt.key() == KEY_LEFTMETA || evt.key() == KEY_RIGHTMETA) {
          return;
        } else if (evt.key() == KEY_UP || evt.key() == KEY_VOLUMEUP || evt.key() == KEY_SCROLLUP ||
                   evt.key() == KEY_PAGEUP) {
          if (offsets.size() <= 1) {
            show_prompt = true;
          } else {
            offsets.pop_back();
            fseek(fp, offsets.back(), SEEK_SET);
          }
        } else {
          if (feof(fp)) {
            return;
          }
          offsets.push_back(ftello(fp));
        }
      }
      ClearText();
    }

    int ch = getc(fp);
    if (ch == EOF) {
      while (text_row_ < text_rows_ - 1) PutChar('\n');
      show_prompt = true;
    } else {
      PutChar(ch);
      if (text_col_ == 0 && text_row_ >= text_rows_ - 1) {
        show_prompt = true;
      }
    }
  }
}

void ScreenRecoveryUI::ShowFile(const std::string& filename) {
  std::unique_ptr<FILE, decltype(&fclose)> fp(fopen(filename.c_str(), "re"), fclose);
  if (!fp) {
    Print("  Unable to open %s: %s\n", filename.c_str(), strerror(errno));
    return;
  }

  char** old_text = text_;
  size_t old_text_col = text_col_;
  size_t old_text_row = text_row_;
  std::vector<bool>* old_text_cont = text_cont_;

  // Swap in the alternate screen and clear it.
  text_ = file_viewer_text_;
  text_cont_ = &file_viewer_text_cont_;
  ClearText();

  ShowFile(fp.get());

  text_ = old_text;
  text_col_ = old_text_col;
  text_row_ = old_text_row;
  text_cont_ = old_text_cont;
}

std::unique_ptr<Menu> ScreenRecoveryUI::CreateMenu(
    const GRSurface* graphic_header, const std::vector<const GRSurface*>& graphic_items,
    const std::vector<std::string>& text_headers, const std::vector<std::string>& text_items,
    size_t initial_selection) const {
  // Graphic rows are drawn inside the card, so validate against that width.
  size_t max_width = static_cast<size_t>(MenuContentWidth());
  // vertical unusable area: margin height + title lines + helper message + high light bar.
  // It is safe to reserve more space.
  size_t max_height = ScreenHeight() - margin_height_ - char_height_ * (title_lines_.size() + 3);
  if (GraphicMenu::Validate(max_width, max_height, graphic_header, graphic_items)) {
    return std::make_unique<GraphicMenu>(graphic_header, graphic_items, initial_selection, *this);
  }

  fprintf(stderr, "Failed to initialize graphic menu, falling back to use the text menu.\n");

  return CreateMenu(text_headers, text_items, initial_selection);
}

std::unique_ptr<Menu> ScreenRecoveryUI::CreateMenu(const std::vector<std::string>& text_headers,
                                                   const std::vector<std::string>& text_items,
                                                   size_t initial_selection) const {
  int menu_char_width = MenuCharWidth();
  int menu_char_height = MenuCharHeight();
  int menu_cols = std::max(1, MenuContentWidth() / menu_char_width);
  bool wrap_selection = !HasThreeButtons() && !HasTouchScreen();
  return std::make_unique<TextMenu>(wrap_selection, menu_cols, text_headers, text_items,
                                    initial_selection, menu_char_height, *menu_draw_funcs_);
}

int ScreenRecoveryUI::SelectMenu(int sel) {
  std::lock_guard<std::mutex> lg(updateMutex);
  if (menu_) {
    int old_sel = menu_->selection();
    sel = menu_->Select(sel);

    if (sel != old_sel) {
      update_screen_locked();
    }
  }
  return sel;
}

int ScreenRecoveryUI::SelectMenu(const Point& p) {
  Point point;

  const auto scaleX = static_cast<double>(p.x()) / ScreenWidth();
  const auto scaleY = static_cast<double>(p.y()) / ScreenHeight();

  // Correct position for touch rotation
  switch (gr_touch_rotation()) {
    case GRRotation::NONE:
      point.x(ScreenWidth() * scaleX);
      point.y(ScreenHeight() * scaleY);
      break;
    case GRRotation::RIGHT:
      point.x(ScreenWidth() * scaleY);
      point.y(ScreenHeight() - (ScreenHeight() * scaleX));
      break;
    case GRRotation::DOWN:
      point.x(ScreenWidth() - (ScreenWidth() * scaleX));
      point.y(ScreenHeight() - (ScreenHeight() * scaleY));
      break;
    case GRRotation::LEFT:
      point.x(ScreenWidth() - (ScreenWidth() * scaleY));
      point.y(ScreenHeight() * scaleX);
      break;
  }

  // Correct position for overscan
  point.x(point.x() - gr_overscan_offset_x());
  point.y(point.y() - gr_overscan_offset_y());

  int new_sel = Device::kNoAction;
  std::lock_guard<std::mutex> lg(updateMutex);
  if (menu_) {
    // Live Dark / Light theme toggle pill (available on every menu screen).
    if (theme_btn_rect_.contains(point.x(), point.y())) {
      light_theme_ = !light_theme_;
      SaveThemePreference();
      update_screen_locked();
      return Device::kNoAction;
    }

    if (!menu_->IsMain()) {
      if (back_btn_rect_.contains(point.x(), point.y())) {
        return Device::kGoBack;
      }
    }

    if (IsBentoHomeLocked()) {
      if (slot_pill_rect_.contains(point.x(), point.y())) {
        return Device::kQuickSwapSlot;
      }
      for (int i = 0; i < 4; ++i) {
        if (bento_rects_[i].contains(point.x(), point.y())) {
          int old_sel = menu_->selection();
          new_sel = menu_->Select(i);
          if (new_sel != -1 && new_sel != old_sel) {
            update_screen_locked();
          }
          return new_sel;
        }
      }
      if (quick_rects_[0].contains(point.x(), point.y())) return Device::kQuickFastbootd;
      if (quick_rects_[1].contains(point.x(), point.y())) return Device::kQuickBootloader;
      if (quick_rects_[2].contains(point.x(), point.y())) return Device::kQuickPowerOff;
      if (logs_btn_rect_.contains(point.x(), point.y())) return Device::kQuickViewLogs;
      return Device::kNoAction;
    }

    if (point.y() >= menu_start_y_ &&
        point.y() < menu_start_y_ + static_cast<int>(menu_->ItemsCount()) * MenuItemHeight()) {
      int old_sel = menu_->selection();
      int relative_sel = (point.y() - menu_start_y_) / MenuItemHeight();
      new_sel = menu_->SelectVisible(relative_sel);
      if (new_sel != -1 && new_sel != old_sel) {
        update_screen_locked();
      }
    }
  }
  return new_sel;
}

int ScreenRecoveryUI::ScrollMenu(int updown) {
  std::lock_guard<std::mutex> lg(updateMutex);
  int sel = Device::kNoAction;
  if (menu_) {
    sel = menu_->Scroll(updown);
    update_screen_locked();
  }
  return sel;
}

size_t ScreenRecoveryUI::ShowMenu(std::unique_ptr<Menu>&& menu, bool menu_only,
                                  const std::function<int(int, bool)>& key_handler,
                                  bool refreshable) {
  // Throw away keys pressed previously, so user doesn't accidentally trigger menu items.
  FlushKeys();

  // If there is a key interrupt in progress, return KeyError::INTERRUPTED without starting the
  // menu.
  if (IsKeyInterrupted()) return static_cast<size_t>(KeyError::INTERRUPTED);

  CHECK(menu != nullptr);

  // Starts and displays the menu
  menu_ = std::move(menu);
  Redraw();

  int selected = menu_->selection();
  int chosen_item = -1;
  while (chosen_item < 0) {
    InputEvent evt = WaitInputEvent();
    if (evt.type() == EventType::EXTRA) {
      if (evt.key() == static_cast<int>(KeyError::INTERRUPTED)) {
        // WaitKey() was interrupted.
        return static_cast<size_t>(KeyError::INTERRUPTED);
      }
      if (evt.key() == static_cast<int>(KeyError::TIMED_OUT)) {  // WaitKey() timed out.
        if (WasTextEverVisible()) {
          continue;
        } else {
          LOG(INFO) << "Timed out waiting for key input; rebooting.";
          menu_.reset();
          Redraw();
          return static_cast<size_t>(KeyError::TIMED_OUT);
        }
      }
    }

    int action = Device::kNoAction;
    if (evt.type() == EventType::TOUCH) {
      int touch_sel = SelectMenu(evt.pos());
      if (touch_sel < 0) {
        action = touch_sel;
      } else {
        action = Device::kInvokeItem;
        selected = touch_sel;
      }
    } else {
      bool visible = IsTextVisible();
      action = key_handler(evt.key(), visible);
    }

    if (action < 0) {
      switch (action) {
        case Device::kHighlightUp:
          selected = SelectMenu(--selected);
          break;
        case Device::kHighlightDown:
          selected = SelectMenu(++selected);
          break;
        case Device::kHighlightFirst:
          selected = SelectMenu(0);
          break;
        case Device::kHighlightLast:
          selected = SelectMenu(menu_->ItemsCount() - 1);
          break;
        case Device::kScrollUp:
          selected = ScrollMenu(-1);
          break;
        case Device::kScrollDown:
          selected = ScrollMenu(1);
          break;
        case Device::kInvokeItem:
          if (selected < 0) {
            chosen_item = Device::kGoBack;
          } else {
            chosen_item = selected;
          }
          break;
        case Device::kNoAction:
          break;
        case Device::kGoBack:
          chosen_item = Device::kGoBack;
          break;
        case Device::kGoHome:
          chosen_item = Device::kGoHome;
          break;
        case Device::kDoSideload:
          chosen_item = Device::kDoSideload;
          break;
        case Device::kRefresh:
          if (refreshable) {
            chosen_item = Device::kRefresh;
          }
          break;
        case Device::kQuickFastbootd:
        case Device::kQuickBootloader:
        case Device::kQuickPowerOff:
        case Device::kQuickViewLogs:
        case Device::kQuickSwapSlot:
          if (!menu_only) {
            chosen_item = action;
          }
          break;
      }
    } else if (!menu_only) {
      chosen_item = action;
    }

    if (chosen_item == Device::kGoBack || chosen_item == Device::kGoHome ||
        chosen_item == Device::kDoSideload || chosen_item == Device::kRefresh ||
        chosen_item == Device::kQuickFastbootd || chosen_item == Device::kQuickBootloader ||
        chosen_item == Device::kQuickPowerOff || chosen_item == Device::kQuickViewLogs ||
        chosen_item == Device::kQuickSwapSlot) {
      break;
    }
  }

  menu_.reset();

  return chosen_item;
}

size_t ScreenRecoveryUI::ShowMenu(const std::vector<std::string>& headers,
                                  const std::vector<std::string>& items, size_t initial_selection,
                                  bool menu_only,
                                  const std::function<int(int, bool)>& key_handler,
                                  bool refreshable) {
  auto menu = CreateMenu(headers, items, initial_selection);
  if (menu == nullptr) {
    return initial_selection;
  }

  return ShowMenu(std::move(menu), menu_only, key_handler, refreshable);
}

size_t ScreenRecoveryUI::ShowPromptWipeDataMenu(const std::vector<std::string>& backup_headers,
                                                const std::vector<std::string>& backup_items,
                                                const std::function<int(int, bool)>& key_handler) {
  auto wipe_data_menu = CreateMenu(backup_headers, backup_items, 0);
  if (wipe_data_menu == nullptr) {
    return 0;
  }

  return ShowMenu(std::move(wipe_data_menu), true, key_handler);
}

size_t ScreenRecoveryUI::ShowPromptWipeDataConfirmationMenu(
    const std::vector<std::string>& backup_headers, const std::vector<std::string>& backup_items,
    const std::function<int(int, bool)>& key_handler) {
  auto confirmation_menu =
      CreateMenu(wipe_data_confirmation_text_.get(),
                 { cancel_wipe_data_text_.get(), factory_data_reset_text_.get() }, backup_headers,
                 backup_items, 0);
  if (confirmation_menu == nullptr) {
    return 0;
  }

  return ShowMenu(std::move(confirmation_menu), true, key_handler);
}

bool ScreenRecoveryUI::IsTextVisible() {
  std::lock_guard<std::mutex> lg(updateMutex);
  int visible = show_text;
  return visible;
}

bool ScreenRecoveryUI::WasTextEverVisible() {
  std::lock_guard<std::mutex> lg(updateMutex);
  int ever_visible = show_text_ever;
  return ever_visible;
}

void ScreenRecoveryUI::ShowText(bool visible) {
  std::lock_guard<std::mutex> lg(updateMutex);
  show_text = visible;
  if (show_text) show_text_ever = true;
  update_screen_locked();
}

void ScreenRecoveryUI::Redraw() {
  std::lock_guard<std::mutex> lg(updateMutex);
  update_screen_locked();
}

void ScreenRecoveryUI::KeyLongPress(int) {
  // Redraw so that if we're in the menu, the highlight
  // will change color to indicate a successful long press.
  Redraw();
}

void ScreenRecoveryUI::SetLocale(const std::string& new_locale) {
  locale_ = new_locale;
  rtl_locale_ = false;

  if (!new_locale.empty()) {
    size_t separator = new_locale.find('-');
    // lang has the language prefix prior to the separator, or full string if none exists.
    std::string lang = new_locale.substr(0, separator);

    // A bit cheesy: keep an explicit list of supported RTL languages.
    if (lang == "ar" ||  // Arabic
        lang == "fa" ||  // Persian (Farsi)
        lang == "he" ||  // Hebrew (new language code)
        lang == "iw" ||  // Hebrew (old language code)
        lang == "ur") {  // Urdu
      rtl_locale_ = true;
    }
  }
}

int ScreenRecoveryUI::SetSwCallback(int code, int value) {
  if (!is_graphics_available) { return -1; }
  if (code > SW_MAX) { return -1; }
  if (code != SW_LID) { return 0; }

  /* detect dual display */
  if (!gr_has_multiple_connectors()) { return -1; }

  /* turn off all screen */
  gr_fb_blank(true, DirectRenderManager::DRM_INNER);
  gr_fb_blank(true, DirectRenderManager::DRM_OUTER);
  gr_color(0, 0, 0, 255);
  gr_clear();

  /* turn on the screen */
  gr_fb_blank(false, value);
  gr_flip();

  /* set the retation */
  std::string rotation_str;
  if (value == DirectRenderManager::DRM_OUTER) {
    rotation_str =
      android::base::GetProperty("ro.minui.second_rotation", "ROTATION_NONE");
  } else {
    rotation_str =
      android::base::GetProperty("ro.minui.default_rotation", "ROTATION_NONE");
  }

  if (rotation_str == "ROTATION_RIGHT") {
    gr_rotate(GRRotation::RIGHT);
  } else if (rotation_str == "ROTATION_DOWN") {
    gr_rotate(GRRotation::DOWN);
  } else if (rotation_str == "ROTATION_LEFT") {
    gr_rotate(GRRotation::LEFT);
  } else {  // "ROTATION_NONE" or unknown string
    gr_rotate(GRRotation::NONE);
  }
  Redraw();

  return 0;
}
