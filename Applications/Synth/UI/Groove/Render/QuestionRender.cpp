// The questions: a confirm, a notice, and the link with another device. Each takes the whole screen between the edge
// keys. Its answers grow out of the keys that give them, NO out of ESC at the top left and YES out of ENTER at the
// right, and what it is about stands between them in headline type.
#include "Applications/Synth/UI/Groove/Render/GrooveRenderer.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>

#include "Applications/Synth/UI/Groove/Render/Effects.h"
#include "Applications/Synth/UI/Groove/Render/Theme.h"

namespace groove::render {

namespace {

using namespace groove::theme;

constexpr Rect kSheet{kStripWidth, 0, kGlyphColumnX - kStripWidth, kScreenHeight};
constexpr int kLeft = kContentX;
constexpr int kRight = kContentRight;
constexpr int kWidth = kRight - kLeft;
constexpr Rect kNoKey{kSheet.x, 0, 52, 18};
constexpr Rect kYesKey{kSheet.x + kSheet.width - 76, 68, 76, 31};
constexpr Rect kBand{kNoKey.x + kNoKey.width + 4, 0, kSheet.x + kSheet.width - kNoKey.x - kNoKey.width - 4, kNoKey.height};
constexpr int kSubjectWidth = kYesKey.x - kLeft - 6;
constexpr int kRuleY = 104;
constexpr int kDetailY = 109;
constexpr int kDetailPitch = 13;

// An answer as a key pushed out of the screen's edge, its free lower corner cut.
void DrawAnswer(Gfx& g, const Rect& key, std::string_view text, Font font, Color color, bool filled, bool fromLeft)
{
  constexpr int kCut = 6;
  if (filled) g.Fill(key, color);
  else g.Stroke(key, color);
  for (int row = 0; row < kCut; ++row)
  {
    const int width = row + 1;
    const int y = key.y + key.height - kCut + row;
    const int x = fromLeft ? key.x + key.width - width : key.x;
    g.HLine(x, y, width, kBlack);
    if (!filled) g.Pixel(fromLeft ? x - 1 : x + width, y, color);
  }
  g.TextAligned(key, text, filled ? kBlack : kInk, font, Align::Center);
}

// The largest of the headline sizes `text` fits the width in. Returns its height.
int DrawHeadline(Gfx& g, int x, int y, int width, std::string_view text, Color color, int scaleY)
{
  struct Size { Font font; int scaleX; };
  for (const Size size : {Size{Font::Huge, 2}, Size{Font::Huge, 1}, Size{Font::Large, 1}, Size{Font::Small, 1}})
  {
    const int gap = 3 * size.scaleX;  // after the last letter
    if (Gfx::Measure(text, size.font) * size.scaleX - gap > width && size.font != Font::Small) continue;
    const std::size_t fit = static_cast<std::size_t>((width + gap) / (Gfx::Advance(size.font) * size.scaleX));
    g.TextScaled(x, y, text.substr(0, fit), color, size.font, size.scaleX, scaleY);
    return Gfx::CapHeight(size.font) * scaleY;
  }
  return 0;
}

// Where the first of two lines of `width` ends: between words when there is a space.
std::size_t LineEnd(std::string_view text, int width, Font font)
{
  const std::size_t fit = static_cast<std::size_t>(width / Gfx::Advance(font));
  if (text.size() <= fit) return text.size();
  const std::size_t space = text.rfind(' ', fit);
  return space == std::string_view::npos || space == 0 ? fit : space;
}

std::string_view SecondLine(std::string_view text, std::size_t end)
{
  text.remove_prefix(end);
  if (!text.empty() && text.front() == ' ') text.remove_prefix(1);
  return text;
}

// `text` on at most two lines, the second one cut when it is still too long.
void DrawWrapped(Gfx& g, int x, int y, int width, int pitch, std::string_view text, Color color, Font font)
{
  const std::size_t end = LineEnd(text, width, font);
  g.Text(x, y, text.substr(0, end), color, font);
  g.TextFit(x, y + pitch, width, SecondLine(text, end), color, font);
}

void DrawDetail(Gfx& g, std::string_view detail, Color first)
{
  for (int line = 0; !detail.empty() && line < 2; ++line)
  {
    const std::size_t end = detail.find('\n');
    const std::string_view text = detail.substr(0, end);
    const bool wide = Gfx::Measure(text, Font::Small) > kWidth;
    if (end == std::string_view::npos && line == 0 && wide)
    {
      DrawWrapped(g, kLeft, kDetailY, kWidth, kDetailPitch, text, first, Font::Small);
      return;
    }
    g.TextFit(kLeft, kDetailY + line * kDetailPitch, kWidth, text, line == 0 ? first : kDim, wide ? Font::Micro : Font::Small);
    detail = end == std::string_view::npos ? std::string_view() : detail.substr(end + 1);
  }
}

// What is done, as large as it fits ("DELETE"), to what ("P03?") beside the key that does it, and what is lost.
void DrawConfirm(Gfx& g, const Modal& modal)
{
  const Color accent = modal.danger ? kRec : kInk;
  DrawAnswer(g, kNoKey, "NO", Font::Large, kDim, false, true);
  if (modal.danger) fx::Stripes(g, kBand, accent, 6);
  else g.Fill(kBand, accent);
  const std::string_view title = modal.title;
  const std::size_t space = title.find(' ');
  DrawHeadline(g, kLeft, 22, kWidth, title.substr(0, space), kInk, 2);
  if (space != std::string_view::npos)
  {
    const std::string_view what = title.substr(space + 1);
    if (Gfx::Measure(what, Font::Huge) - 3 <= kSubjectWidth) g.Text(kLeft, kYesKey.y + 5, what, accent, Font::Huge);
    else if (Gfx::Measure(what, Font::Large) <= kSubjectWidth) g.Text(kLeft, kYesKey.y + 9, what, accent, Font::Large);
    else if (Gfx::Measure(SecondLine(what, LineEnd(what, kSubjectWidth, Font::Large)), Font::Large) <= kSubjectWidth)
      DrawWrapped(g, kLeft, kYesKey.y, kSubjectWidth, 17, what, accent, Font::Large);
    else DrawWrapped(g, kLeft, kYesKey.y + 5, kSubjectWidth, kDetailPitch, what, accent, Font::Small);
  }
  DrawAnswer(g, kYesKey, "YES", Font::Large, accent, true, false);
  g.HLine(kLeft, kRuleY - 1, kWidth, accent);
  DrawDetail(g, modal.detail, accent);
}

// Only says something: one key, and what it says. With rows (MISSING FILES) a track and its file a row: a name too long
// for the row scrolls, holding still a moment at either end, `age` after the notice opened.
void DrawNotice(Gfx& g, const Modal& modal, std::uint32_t age)
{
  DrawAnswer(g, kYesKey, "OK", Font::Large, kInk, true, false);
  g.HLine(kLeft, kRuleY - 1, kWidth, kInk);
  if (modal.items.empty())
  {
    fx::Stripes(g, Rect{kSheet.x, 0, kSheet.width, kNoKey.height - 6}, kInk, 6);
    DrawHeadline(g, kLeft, 20, kWidth, modal.title, kInk, 2);
    DrawDetail(g, modal.detail, kRec);
    return;
  }
  DrawHeadline(g, kLeft, 3, kWidth, modal.title, kRec, 2);
  const int nameX = kLeft + 4 * Gfx::Advance(Font::Micro);
  int y = 36;
  for (const ListItem& row : modal.items)
  {
    const std::size_t fit = static_cast<std::size_t>((kRight - nameX) / Gfx::Advance(Font::Micro));
    g.Text(kLeft, y, row.id, kDim);
    std::string_view name = row.label;
    if (name.size() > fit)
    {
      const std::size_t last = name.size() - fit;
      const std::size_t tick = (age / 125) % (last + 17);
      name.remove_prefix((std::min)(last, tick > 8 ? tick - 8 : 0));
    }
    g.Text(nameX, y, name.substr(0, fit), kInk);
    y += 8;
  }
  // What the rows mean for the project: not loaded, or waiting.
  g.TextFit(kLeft, kYesKey.y + 9, kSubjectWidth, modal.detail, kInk, Font::Large);
}

// A device's name in two: the firmware, and the board's own four at its end, which tell two of them apart.
struct DeviceName {
  explicit DeviceName(std::string_view name)
  {
    const std::size_t space = name.rfind(' ');
    if (space == std::string_view::npos) board = name;
    else { kind = name.substr(0, space); board = name.substr(space + 1); }
  }
  std::string_view kind;
  std::string_view board;
};

// The other device in the largest type there is, for a look across the table: is it that one? Below, the time left.
void DrawLinkQuestion(Gfx& g, const Controller& controller, const Modal& modal, std::uint32_t now)
{
  const Device::Link::Status link = controller.HostView().QueryLink().status;
  const DeviceName other(modal.title), self(link.name);
  const bool asked = modal.linkStage == LinkStage::Asked;
  const bool waiting = modal.linkStage == LinkStage::Waiting;
  const bool over = !asked && !waiting;

  // The band: what is asked, on stripes that move while the other one's answer is out.
  if (waiting) fx::Stripes(g, kBand, kTab, 6, -static_cast<int>(now / 60));
  else g.Fill(kBand, over ? kFaint : kTab);
  const std::string_view head = asked ? "PLAY IN STEP?" : waiting ? "ASKING" : "NOT LINKED";
  const int headWidth = Gfx::Measure(head, Font::Small) + 6;
  if (waiting) g.Fill(Rect{kBand.x, kBand.y, headWidth + 2, kBand.height}, kTab);
  g.Text(kBand.x + 5, kBand.y + 5, head, kBlack, Font::Small);
  if (!over) DrawAnswer(g, kNoKey, waiting ? "CANCEL" : "NO", waiting ? Font::Small : Font::Large, kDim, false, true);

  g.Text(kLeft, 24, other.kind, over ? kFaint : kDim, Font::Small);
  DrawHeadline(g, kLeft, 36, kSubjectWidth, other.board, over ? kFaint : kInk, 3);

  // This device, small: what the other one's user reads in large type.
  g.Text(kYesKey.x + 4, 24, "YOU", over ? kFaint : kDim, Font::Small);
  g.TextFit(kYesKey.x + 4, 36, kRight - kYesKey.x - 4, self.board, over ? kFaint : kTab, Font::Large);
  if (over)
  {
    const Rect bar{kSheet.x, 55, kSheet.width, 26};
    g.Fill(bar, kRec);
    g.TextAligned(bar, modal.linkStage == LinkStage::SaidNo ? "SAID NO" : "NO ANSWER", kBlack, Font::Large, Align::Center);
    return;
  }
  if (asked) DrawAnswer(g, kYesKey, "LINK", Font::Large, kTab, true, false);
  else
  {
    g.Text(kYesKey.x + 4, kYesKey.y + 3, "YOU SAID", kDim);
    g.Text(kYesKey.x + 4, kYesKey.y + 14, "YES", kTab, Font::Large);
  }

  // A box a second, out one after the other from the right.
  const std::uint32_t left = asked ? link.offerLeftMs : link.waitingLeftMs;
  constexpr int kSeconds = static_cast<int>(Device::Link::kAskMs / 1000);
  const int seconds = std::min(kSeconds, static_cast<int>((left + 999) / 1000));
  for (int index = 0; index < kSeconds; ++index)
  {
    const int x = index * (kWidth + 2) / kSeconds;
    const Rect box{kLeft + x, kRuleY, (index + 1) * (kWidth + 2) / kSeconds - x - 2, 7};
    if (index < seconds) g.Fill(box, seconds <= 3 ? kRec : kTab);
    else g.Dither(box, kFaint, 6);
  }
  char count[8];
  std::snprintf(count, sizeof(count), "%02d", seconds);
  const int countX = kRight - Gfx::Measure(count, Font::Large);
  g.Text(countX, 117, count, seconds <= 3 ? kRec : kInk, Font::Large);
  if (asked)
  {
    g.Text(kLeft, 116, "ONE TEMPO, ONE BEAT,", kInk);
    g.Text(kLeft, 126, "ONE PLAY KEY FOR BOTH", kInk);
  }
  else
  {
    g.Text(kLeft, 116, "NOW PRESS ENTER ON", kInk);
    g.TextFit(kLeft, 126, countX - kLeft - 6, modal.title, kTab);
  }
}

constexpr int kMiddle = kScreenWidth / 2;

// Both devices as one field: this one's half and the other one's.
void DrawHalves(Gfx& g, int y, int height)
{
  g.Fill(Rect{0, y, kMiddle, height}, kTab);
  g.Fill(Rect{kMiddle, y, kScreenWidth - kMiddle, height}, kInk);
}

// A word that lies across both.
void DrawLinkedSheet(Gfx& g, const Controller& controller, std::uint32_t age)
{
  const Device::Link::Status link = controller.HostView().QueryLink().status;
  DrawHalves(g, 0, kScreenHeight);
  // It lands: two hard steps, then still.
  const std::uint32_t landed = age - kLinkWordMs;
  const int y = 33 + (landed < 50 ? -6 : landed < 100 ? 3 : 0);
  g.TextScaled(15, y, "LINKED", kBlack, Font::Huge, 2, 3);
  const DeviceName self(link.name), other(controller.State().linkedWith);
  g.Text(15, 10, self.board, kBlack, Font::Large);
  g.Text(kScreenWidth - 13 - Gfx::Measure(other.board, Font::Large), 10, other.board, kBlack, Font::Large);
  // Out from the seam: the two halves pass something to each other.
  const int reach = std::min(34, static_cast<int>(landed / 40) * 4);
  fx::Stripes(g, Rect{kMiddle - reach, 12, reach * 2, 10}, kBlack, 4, static_cast<int>(age / 50));
  char text[24];
  std::snprintf(text, sizeof(text), "%u DEVICES", static_cast<unsigned>(std::max<std::size_t>(2, link.members)));
  g.Text(15, 111, text, kBlack, Font::Small);
  std::snprintf(text, sizeof(text), "%u BPM", static_cast<unsigned>((link.milliBpm + 500) / 1000));
  g.Text(kScreenWidth - 13 - Gfx::Measure(text, Font::Small), 111, text, kBlack, Font::Small);
}

}  // namespace

void Question(Gfx& g, const Controller& controller, Animator& animator, const Modal& modal, float t)
{
  // Two sheets out of the edges, ESC's and ENTER's; they meet in the middle, and go back the way they came.
  const int reach = static_cast<int>(std::lround(t * static_cast<float>(kSheet.width) / 2.0f));
  const int parts = t < 1.0f ? 2 : 1;
  for (int part = 0; part < parts; ++part)
  {
    const Rect sheet = parts == 1 ? kSheet : Rect{part == 0 ? kSheet.x : kSheet.x + kSheet.width - reach, 0, reach, kScreenHeight};
    g.SetClip(sheet);
    g.Fill(sheet, kBlack);
    if (modal.kind == ModalKind::Link) DrawLinkQuestion(g, controller, modal, animator.Now());
    else if (modal.confirmPurpose == ConfirmPurpose::Notice) DrawNotice(g, modal, animator.Now() - animator.ModalOpenedAt());
    else DrawConfirm(g, modal);
    if (parts == 2)
      g.Fill(Rect{part == 0 ? sheet.x + sheet.width - 2 : sheet.x, 0, 2, kScreenHeight},
             modal.kind == ModalKind::Link ? kTab : modal.danger ? kRec : kInk);
  }
  g.ResetClip();
}

void Linked(Gfx& g, const Controller& controller, std::uint32_t now)
{
  const std::uint32_t at = controller.State().linkedAt;
  if (at == 0 || now - at >= kLinkedMs) return;
  const std::uint32_t age = now - at;
  // The panel shows a frame while it is being sent: big things move in steps, or they tear.
  if (age < kLinkMeetMs)
  {
    constexpr std::array<int, 5> kReach{{24, 60, 92, 112, 120}};
    const int reach = kReach[std::min<std::size_t>(age / 50, kReach.size() - 1)];
    const Device::Link::Status link = controller.HostView().QueryLink().status;
    const DeviceName self(link.name), other(controller.State().linkedWith);
    g.Fill(Rect{0, 0, reach, kScreenHeight}, kTab);
    g.Fill(Rect{kScreenWidth - reach, 0, reach, kScreenHeight}, kInk);
    g.TextScaled(reach - 80, 36, self.board, kBlack, Font::Huge, 1, 3);
    g.TextScaled(kScreenWidth - reach + 11, 36, other.board, kBlack, Font::Huge, 1, 3);
    return;
  }
  if (age < kLinkWordMs)
  {
    g.Fill(Rect{0, 0, kScreenWidth, kScreenHeight}, kInk);
    return;
  }
  if (age < kLinkOpenMs)
  {
    DrawLinkedSheet(g, controller, age);
    return;
  }
  // Out as a blind opens: every slat thinner by three rows a step, the middle one first. The screen is behind it.
  constexpr int kSlats = 9;
  constexpr int kSlatHeight = kScreenHeight / kSlats;
  for (int slat = 0; slat < kSlats; ++slat)
  {
    const int late = static_cast<int>(age - kLinkOpenMs) - std::abs(slat - kSlats / 2) * 25;
    const int height = late < 0 ? kSlatHeight : kSlatHeight - 3 * (late / 40 + 1);
    if (height > 0) DrawHalves(g, slat * kSlatHeight + (kSlatHeight - height) / 2, height);
  }
}

}  // namespace groove::render
