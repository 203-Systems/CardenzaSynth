#include "Applications/Synth/UI/Groove/Render/GrooveRenderer.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "CardenzaBuildInfo.h"
#include "Library/Synth/Core/Engines/Chop/ChopSynthEngine.h"
#include "Library/Synth/Core/Engines/SoundFont/SoundFontSynthEngine.h"
#include "Applications/Synth/Runtime/SoundFont/SoundFonts.h"
#include "Library/Synth/Core/Engines/Plaits/PlaitsSynthEngine.h"
#include "Library/Synth/Core/Engines/Wave/WaveParameters.h"
#include "Library/Synth/Core/Engines/Vocal/VocalSynthEngine.h"
#include "Applications/Synth/UI/Groove/Render/Effects.h"
#include "Applications/Synth/UI/Groove/Render/Theme.h"
#include "Applications/Synth/UI/Groove/Render/Widgets.h"

namespace groove::render {

namespace {

using namespace groove::theme;
using widgets::Cell;
using widgets::CellSpan;
using widgets::CellStyle;

constexpr std::uint32_t kRippleMs = 300;
// The playhead flashes the step it enters, then the step stays outlined while it plays.
constexpr std::uint32_t kStepFlashMs = 160;
constexpr std::uint32_t kAfterglowMs = 380;

float ParamFraction(const synth::SynthParameterInfo& info)
{
  if (info.kind != synth::SynthParameterKind::Continuous || info.maxValue <= info.minValue) return -1.0f;
  return static_cast<float>(info.value - info.minValue) / static_cast<float>(info.maxValue - info.minValue);
}

float EngineValue(const synth::ISynthEngine* engine, const char* id, float fallback = 0.0f)
{
  synth::SynthParameterInfo info;
  if (engine == nullptr || !engine->GetParameterInfo(id, info) || info.maxValue <= info.minValue) return fallback;
  return static_cast<float>(info.value - info.minValue) / static_cast<float>(info.maxValue - info.minValue);
}

int EngineRaw(const synth::ISynthEngine* engine, const char* id, int fallback = 0)
{
  synth::SynthParameterInfo info;
  return engine != nullptr && engine->GetParameterInfo(id, info) ? info.value : fallback;
}

// Engine parameter that glides to its new value, so graphs morph instead of jumping.
float Glide(Animator& animator, std::size_t track, const synth::ISynthEngine* engine, const char* id, float fallback = 0.0f)
{
  return animator.Smooth(Animator::Key(id, static_cast<std::uint32_t>(track) * 977u + 13u), EngineValue(engine, id, fallback), 80.0f);
}

bool InArea(const GraphicArea& area, std::size_t index)
{
  const std::size_t row = index / kGridColumns;
  const std::size_t column = index % kGridColumns;
  return area.rows > 0 && row >= area.row && row < area.row + area.rows && column >= area.column && column < area.column + area.columns;
}

std::string Pad2(std::size_t value)
{
  char text[12];
  std::snprintf(text, sizeof(text), "%02u", static_cast<unsigned>(value));
  return text;
}

// The name of the word a step of a vocal track sings ("?" for one its singer does not have); empty
// for a step without a word of its own, and on any other track.
std::string StepWordName(const Controller& controller, int word)
{
  const synth::VocalSynthEngine* vocal = controller.ActiveVocal();
  return vocal == nullptr || word < 0 ? std::string() : vocal->WordName(word);
}

std::string UpperText(std::string text)
{
  for (char& c : text)
    if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
  return text;
}

void GridRipple(Gfx& g, Animator& animator, std::size_t index, Color color)
{
  const std::uint32_t pressed = animator.GridPressedAt(index);
  if (pressed == 0) return;
  fx::Ripple(g, Cell(index / kGridColumns, index % kGridColumns), fx::Progress(animator.Now(), pressed, kRippleMs), color);
}

// How hard, in the four steps of the pad rows: solid, checker, a quarter, an eighth.
constexpr std::array<int, 4> kDrumDensity{{16, 8, 4, 2}};
int DrumDensity(std::uint8_t velocity) { return kDrumDensity[DrumRowForVelocity(velocity)]; }

int FloorDiv(int value, int divisor) { return value >= 0 ? value / divisor : -((-value + divisor - 1) / divisor); }

// HITS on screen: a note that fires more than once in its step is cut into its hits, a piece for each
// (as long as it sounds, SequencerHitGatePulses: up to the next hit, the last one to the end of a
// longer note), two black pixels between them (one would read as a hole of the dither, and a run of
// rolled notes as one band). `draw(piece, attack)` gets each piece on a row of
// `column` pixels a step from `x0`, clipped to `right`, from a note starting `startPulse` pulses after
// x0 (negative: carried over from the page before); `attack` when the piece's own start is on the
// row: that column is the hit, drawn solid so it reads through any dither.
template <typename Draw>
void ForEachHit(int x0, int right, int column, int startPulse, std::uint16_t lengthPulses, std::uint8_t hits, int y, int height, Draw draw)
{
  const int step = synth::kSequencerPulsesPerStep;
  const int spacing = synth::SequencerHitSpacingPulses(hits);
  const std::uint16_t length = std::max<std::uint16_t>(1, lengthPulses);
  for (std::uint8_t hit = 0; hit < hits; ++hit)
  {
    const int from = startPulse + hit * spacing;
    const int left = x0 + FloorDiv(from * column, step);
    int end = x0 + FloorDiv((from + synth::SequencerHitGatePulses(hits, hit, length)) * column, step) - 1;
    if (hit + 1 < hits) end = std::min(end, x0 + FloorDiv((from + spacing) * column, step) - 2);
    end = std::max(end, left + 1);
    const int shownLeft = std::max(left, x0);
    const int shownEnd = std::min(end, right);
    if (shownEnd > shownLeft) draw(Rect{shownLeft, y, shownEnd - shownLeft, height}, left >= x0);
  }
}

// The kit's eight drums in one row, like the eight pad columns on the keyboard (a column is a drum).
// With fill (VOICE) they take the whole area, as the keyboard of a melodic track does, less the room
// a hit kicks them up; otherwise (the KIT page's graphic) a strip of at most 24 px in its middle.
void DrawPads(Gfx& g, const Controller& controller, Animator& animator, const Rect& area, const synth::ISynthEngine* engine,
              bool fill = false)
{
  constexpr int kGap = 2;
  constexpr int kKickRoom = 3;  // how far a hit kicks a pad up, at most
  const int padWidth = (area.width - kGap * 7) / 8;
  const int padHeight = fill ? area.height - kKickRoom : std::min(area.height, 24);
  const int left = area.x + (area.width - (padWidth * 8 + kGap * 7)) / 2;
  const int top = fill ? area.y + kKickRoom : area.y + (area.height - padHeight) / 2;
  static constexpr std::array<const char*, 8> kIds{{"kick.level", "snare.level", "closed_hat.level", "open_hat.level",
                                                    "clap.level", "tom.level", "cowbell.level", "maraca.level"}};
  const std::uint32_t now = animator.Now();
  for (std::size_t pad = 0; pad < 8; ++pad)
  {
    const Rect rect{left + static_cast<int>(pad) * (padWidth + kGap), top, padWidth, padHeight};
    const bool held = controller.IsNoteHeld(kDrumNotes[pad]);
    const float hit = fx::Decay(now, animator.NoteHitAt(kDrumNotes[pad]), kAfterglowMs);
    const float level = Glide(animator, controller.State().track, engine, kIds[pad], 0.8f);
    // How hard shows in how dense the pad fills, and in how far a hit kicks it up.
    const float strength = static_cast<float>(animator.DrumHitVelocity(pad)) / 127.0f;
    const int density = DrumDensity(animator.DrumHitVelocity(pad));
    const int kick = static_cast<int>(hit * hit * strength * 3.0f);
    const Rect body{rect.x, rect.y - kick, rect.width, rect.height};
    const int filled = static_cast<int>(level * static_cast<float>(body.height - 2));
    g.Dither(Rect{body.x + 1, body.y + body.height - 1 - filled, body.width - 2, filled}, kFaint, 4);
    if (held) g.Dither(body, kInk, density);
    else if (hit > 0.0f) g.Dither(body, kInk, static_cast<int>(hit * static_cast<float>(density)));
    g.Stroke(body, held || hit > 0.0f ? kInk : kFaint);
    // The name stays readable on any density.
    const int nameWidth = Gfx::Measure(kDrumNames[pad]);
    const int nameX = body.x + (body.width - nameWidth) / 2;
    if (held || hit > 0.0f) g.Fill(Rect{nameX - 1, body.y + 2, nameWidth + 2, 9}, kBlack);
    g.Text(nameX, body.y + 3, kDrumNames[pad], kInk);
    if (hit > 0.0f) fx::Ripple(g, body, 1.0f - hit, kInk);
  }
}

// The chop's file (below, with the page graphics): VOICE draws it too.
void DrawChopFile(Gfx& g, const Controller& controller, Animator& animator, bool magnified, const Rect& area, bool title);

// A waveform: `peaks` (0..255) one a column across `rect`, mirrored about its middle.
void DrawPeaks(Gfx& g, const Rect& rect, const std::uint8_t* peaks, std::size_t count, Color color)
{
  const int half = rect.height / 2;
  const int middle = rect.y + half;
  for (std::size_t column = 0; column < count && static_cast<int>(column) < rect.width; ++column)
  {
    const int height = static_cast<int>(peaks[column]) * half / 255;
    g.VLine(rect.x + static_cast<int>(column), middle - height, 2 * height + 1, color);
  }
}

// "12.75S": a length or a time of the chop's file.
std::string Seconds(double seconds)
{
  char text[24];
  std::snprintf(text, sizeof(text), "%.2fS", seconds);
  return text;
}

void DrawMiniPiano(Gfx& g, const Rect& rect, const Controller& controller, Animator& animator, int baseNote, bool showScale = false,
                   const std::array<bool, 128>* marked = nullptr)
{
  // The pads' two octaves: from baseNote (a C) to the C two octaves up. Outlined white keys, dithered
  // black keys; held notes (whole chords) light up in the track color and fade after release. With
  // showScale, scale tones carry a dot and the root a bar.
  static constexpr std::array<int, 7> kWhite{{0, 2, 4, 5, 7, 9, 11}};
  static constexpr std::array<int, 7> kBlackAfter{{1, 3, -1, 6, 8, 10, -1}};
  const std::uint32_t now = animator.Now();
  const KeyboardSettings& keys = controller.State().keyboard;
  const Color held = TrackColor(controller.State().track);
  const int whiteCount = 15;  // C to C, two octaves
  const int keyWidth = rect.width / whiteCount;
  const int left = rect.x + (rect.width - keyWidth * whiteCount) / 2;
  auto mark = [&](const Rect& key, int note, Color color) {
    if (!showScale || !InScale(keys, note)) return;
    const bool root = ((note - keys.root) % 12 + 12) % 12 == 0;
    if (root) g.Fill(Rect{key.x + 1, key.y + key.height - 3, key.width - 2, 2}, color);
    else g.Pixel(key.x + key.width / 2, key.y + key.height - 3, color);
  };
  for (int index = 0; index < whiteCount; ++index)
  {
    const int note = baseNote + (index / 7) * 12 + kWhite[static_cast<std::size_t>(index % 7)];
    const Rect key{left + index * keyWidth, rect.y, keyWidth - 1, rect.height};
    const float glow = fx::Decay(now, animator.NoteHitAt(note), kAfterglowMs);
    const bool down = controller.IsChordNoteHeld(note);
    if (down) g.Fill(key, held);
    else
    {
      if (marked != nullptr && note >= 0 && note < 128 && (*marked)[static_cast<std::size_t>(note)]) g.Dither(key, held, 8);
      if (glow > 0.0f) g.Dither(key, kInk, static_cast<int>(glow * 11.0f));
      g.Stroke(key, kDim);
    }
    mark(key, note, down ? kBlack : kInk);
  }
  for (int index = 0; index < whiteCount; ++index)
  {
    const int black = kBlackAfter[static_cast<std::size_t>(index % 7)];
    if (black < 0 || index + 1 == whiteCount) continue;
    const int note = baseNote + (index / 7) * 12 + black;
    const Rect key{left + index * keyWidth + keyWidth * 2 / 3, rect.y, keyWidth * 2 / 3, rect.height * 3 / 5};
    const bool down = controller.IsChordNoteHeld(note);
    const float glow = fx::Decay(now, animator.NoteHitAt(note), kAfterglowMs);
    const bool chordTone = marked != nullptr && note >= 0 && note < 128 && (*marked)[static_cast<std::size_t>(note)];
    g.Fill(key, down || chordTone ? held : kBlack);
    if (!down && !chordTone)
    {
      g.Dither(Rect{key.x + 1, key.y, key.width - 2, key.height - 1}, glow > 0.0f ? held : kDim, glow > 0.0f ? 4 + static_cast<int>(glow * 10.0f) : 8);
      g.Stroke(key, kFaint);
    }
    mark(key, note, kInk);
  }
  // Each octave's C named, as on the pads' bottom left of each pair of rows.
  for (const int octave : {0, 1})
  {
    const int c = baseNote + octave * 12;
    g.Text(left + octave * 7 * keyWidth + 2, rect.y + rect.height - 9, NoteName(c), controller.IsChordNoteHeld(c) ? kBlack : kDim);
  }
}

void DrawVoice(Gfx& g, const Controller& controller, Animator& animator, const Rect& area)
{
  const UiState& state = controller.State();
  const Host& host = controller.HostView();
  const std::uint32_t now = animator.Now();
  const auto* engine = host.Engine(state.track);
  const std::string name = engine != nullptr ? engine->CurrentPresetName() : std::string("NO ENGINE");
  const Font font = Gfx::Measure(name, Font::Huge) <= area.width ? Font::Huge : Font::Large;
  const bool huge = font == Font::Huge;
  // The preset name decodes whenever it changes (SUB / ADD, browser, track switch). A name in the
  // huge font sits higher and closer to the info line, so the keyboard or the drum pads below keep
  // one height whatever the name.
  const std::uint32_t changed = std::max(animator.PresetChangedAt(state.track), animator.TrackChangedAt());
  fx::DecodeText(g, area.x, area.y + (huge ? -1 : 2), name, kInk, font, fx::Progress(now, changed, 420), changed / 7 + now / 60, area.width);
  const int infoY = area.y + (huge ? 23 : 21);
  int x = g.Text(area.x, infoY, EngineShortName(host.EngineKind(state.track)), TrackColor(state.track));
  if (engine != nullptr && engine->CurrentPresetId().rfind("user.", 0) == 0) x = g.Text(x + 6, infoY, "USER", kFn);
  if (const synth::VocalSynthEngine* vocal = synth::VocalSynthEngine::From(engine))
  {
    // A vocal track: who sings (the pack's own name), in place of the keyboard's layout; with a lyric,
    // how long it is (the keys sing it rather than the track's word).
    const std::size_t lyric = vocal->LyricLength();
    g.TextFit(x + 8, infoY, area.x + area.width - x - 8, UpperText(vocal->Pack().Name()) + (lyric > 0 ? "  LYRIC " + std::to_string(lyric) : std::string()),
              kDim);
  }
  else if (host.EngineKind(state.track) == synth::SynthEngineKind::Chop)
  {
    // A chop track: its file and how long it is, in place of the keyboard's layout. Without one the
    // waveform's line below says so (DrawChopFile).
    const auto sampler = host.Sampler().BuildUiState(state.track);
    if (sampler.hasSample)
      g.TextFit(x + 8, infoY, area.x + area.width - x - 8,
                sampler.sampleName + "  " + Seconds(static_cast<double>(sampler.frameCount) / static_cast<double>(std::max<std::uint32_t>(1, sampler.sampleRate))),
                kDim);
  }
  else if (const auto* sf = synth::SoundFontSynthEngine::From(engine))
  {
    // A SoundFont track: its file, in place of the keyboard's layout; LOADING while the patch chosen
    // is read (the one before plays on). When the track is silent, why, in red (no file on the card,
    // its patch did not fit): a patch that failed while another plays on is said once, by the toast.
    const bool silent = !sf->Loading() && !sf->Loaded() && !sf->LoadMessage().empty();
    const std::string detail = sf->Loading() ? "LOADING " + synth::SoundFontLabel(sf->FontFileName())
                               : silent      ? sf->LoadMessage()
                               : sf->HasFont() ? synth::SoundFontLabel(sf->FontFileName())
                                               : std::string("PUT .SF2 IN SOUNDFONTS/");
    const bool loading = sf->Loading() && (now / 400) % 2 == 0;
    g.TextFit(x + 8, infoY, area.x + area.width - x - 8, detail, silent ? kRec : loading ? kInk : kDim);
  }
  else if (host.EngineKind(state.track) != synth::SynthEngineKind::Drums)
  {
    // A MACRO track names its model first: the same preset name can sit on any of them.
    if (host.EngineKind(state.track) == synth::SynthEngineKind::Plaits && engine != nullptr)
      x = g.Text(x + 6, infoY, engine->DescribeParameterValue("osc.model"), kInk);
    const KeyboardSettings& keys = state.keyboard;
    std::string detail = std::string(kLayoutNames[static_cast<std::size_t>(keys.layout)]);
    if (keys.layout != KeyboardLayout::Piano) detail += std::string(" ") + kNoteNames[static_cast<std::size_t>(keys.root)];
    if (keys.layout == KeyboardLayout::Scale) detail += std::string(" ") + kScales[std::min(keys.scale, kScales.size() - 1)].label;
    detail += "  OCT " + std::string(keys.octave > 0 ? "+" : "") + std::to_string(keys.octave);
    // After a MACRO model, USER and a long scale it would run past the content's edge: cut it as the
    // other engines' lines are.
    g.TextFit(x + 8, infoY, area.x + area.width - x - 8, detail, kDim);
  }
  const int pianoTop = area.y + 33;
  const Rect lower{area.x, pianoTop, area.width, area.y + area.height - pianoTop};
  if (host.EngineKind(state.track) == synth::SynthEngineKind::Drums)
  {
    DrawPads(g, controller, animator, lower, engine, true);
    return;
  }
  if (host.EngineKind(state.track) == synth::SynthEngineKind::Chop)
  {
    // The file itself where the keys would be: the same picture as the SAMPLE page, the slices on it
    // and the playhead of the one sounding. The pads show the slices already (their lights), the
    // screen shows what they cut.
    DrawChopFile(g, controller, animator, false, lower, false);
    return;
  }
  const int base = synth::kHomePerformanceBaseMidiNote + state.keyboard.octave * 12;
  DrawMiniPiano(g, lower, controller, animator, base);
}

// The track's insert chain left to right (drive, crush, filter, chorus) and its two sends dropping
// to the master delay and reverb. Active stages fill with their amount; bypassed ones are dotted.
// While the track sounds, signal dots travel the line and into every send that is open.
void DrawFxChain(Gfx& g, const Controller& controller, Animator& animator, const Rect& area)
{
  const Host& host = controller.HostView();
  const std::size_t track = controller.State().track;
  const auto* engine = host.Engine(track);
  const std::uint32_t now = animator.Now();
  const float activity = host.TrackActivity(track);
  const int lineY = area.y + 12;
  const int startX = area.x + 14;
  const int endX = area.x + area.width - 22;
  g.Text(area.x, lineY - 3, "IN", kDim);
  g.HLine(startX, lineY, endX - startX, kFaint);
  g.Text(endX + 3, lineY - 3, "OUT", kDim);

  struct Stage { const char* tag; const char* id; float amount; };
  const int filterValue = EngineRaw(engine, "fx.filter", synth::fx::kFilterCenter);
  const std::array<Stage, 4> stages{{
      {"DRV", "fx.drive", Glide(animator, track, engine, "fx.drive")},
      {"CRS", "fx.crush", Glide(animator, track, engine, "fx.crush")},
      {"FLT", "fx.filter", std::fabs(static_cast<float>(filterValue - synth::fx::kFilterCenter)) / 64.0f},
      {"CHO", "fx.chorus", static_cast<float>(EngineRaw(engine, "fx.chorus")) / 3.0f},
  }};
  const int pitch = (endX - startX) / 4;
  const int boxWidth = pitch - 8;
  for (std::size_t index = 0; index < stages.size(); ++index)
  {
    const Stage& stage = stages[index];
    const Rect box{startX + 4 + static_cast<int>(index) * pitch, lineY - 9, boxWidth, 18};
    const bool on = stage.amount > 0.001f;
    g.Fill(box, kBlack);
    if (on)
    {
      g.Dither(box, kInk, 2 + static_cast<int>(stage.amount * 10.0f));
      g.Stroke(box, kInk);
    }
    else
    {
      g.DottedHLine(box.x, box.y, box.width, kFaint);
      g.DottedHLine(box.x, box.y + box.height - 1, box.width, kFaint);
      g.DottedVLine(box.x, box.y, box.height, kFaint);
      g.DottedVLine(box.x + box.width - 1, box.y, box.height, kFaint);
    }
    const Rect label{box.x + 1, box.y + 1, box.width - 2, 8};
    if (on) g.Fill(Rect{label.x, label.y, Gfx::Measure(stage.tag) + 4, 9}, kBlack);
    g.Text(label.x + 2, label.y + 1, stage.tag, on ? kInk : kFaint);
    if (index == 2 && on)
    {
      // Filter: a tiny slope, falling for low-pass, rising for high-pass.
      const bool highPass = filterValue > synth::fx::kFilterCenter;
      const int x0 = box.x + box.width - 14;
      for (int dx = 0; dx < 11; ++dx)
      {
        const int height = highPass ? std::min(6, dx) : std::min(6, 10 - dx);
        g.Pixel(x0 + dx, box.y + box.height - 3 - height, kInk);
      }
    }
    if (index == 3 && on)
    {
      const std::string mode = synth::fx::kChorusModes[static_cast<std::size_t>(std::clamp(EngineRaw(engine, "fx.chorus"), 0, 3))];
      g.Text(box.x + box.width - Gfx::Measure(mode) - 2, box.y + 10, mode, kInk);
    }
  }

  // Sends: post-fader taps into the master buses.
  const int tapX = endX - 6;
  const int busY = area.y + 30;
  const std::array<const char*, 2> sendIds{{"fx.delay", "fx.reverb"}};
  const std::array<const char*, 2> sendTags{{"DELAY", "REVERB"}};
  const std::array<std::size_t, 2> buses{{synth::fx::kBusDelay, synth::fx::kBusReverb}};
  const int sendWidth = 70;
  bool anySend = false;
  for (std::size_t send = 0; send < 2; ++send)
  {
    const float amount = Glide(animator, track, engine, sendIds[send]);
    anySend = anySend || amount > 0.001f;
    const Rect box{area.x + 52 + static_cast<int>(send) * (sendWidth + 14), busY + 4, sendWidth, area.height - (busY - area.y) - 5};
    const int dropX = box.x + box.width / 2;
    if (amount > 0.001f)
    {
      g.HLine(std::min(dropX, tapX), busY, std::abs(tapX - dropX) + 1, kDim);
      g.VLine(dropX, busY, 4, kDim);
    }
    g.Stroke(box, amount > 0.001f ? kDim : kShade);
    g.Text(box.x + 3, box.y + 3, sendTags[send], amount > 0.001f ? kInk : kFaint);
    widgets::LevelBar(g, Rect{box.x + 3, box.y + box.height - 5, box.width - 6, 2}, amount, kInk, kFaint);
    // The return meter of the master bus: how much is coming back from it right now.
    const float wet = host.FxReturnLevel(buses[send]);
    if (!host.FxBusAvailable(buses[send])) g.Text(box.x + box.width - Gfx::Measure("NO MEM") - 3, box.y + 3, "NO MEM", kRec);
    else if (wet > 0.01f) g.Dither(Rect{box.x + box.width - 8, box.y + 2, 5, box.height - 9}, kTab, static_cast<int>(4.0f + wet * 12.0f));
  }
  if (anySend) g.VLine(tapX, lineY, busY - lineY + 1, kDim);

  // Signal dots while the track sounds.
  if (activity > 0.02f)
  {
    const float travel = static_cast<float>(now % 900) / 900.0f;
    for (int dot = 0; dot < 3; ++dot)
    {
      const float position = std::fmod(travel + static_cast<float>(dot) / 3.0f, 1.0f);
      const int x = startX + static_cast<int>(position * static_cast<float>(endX - startX));
      g.Fill(Rect{x - 1, lineY - 1, 3, 3}, kTab);
    }
  }
}

void DrawSystemInfo(Gfx& g, const Controller& controller, Animator& animator, const Rect& panel);
void DrawLink(Gfx& g, const Controller& controller, Animator& animator, const Rect& area);

// The chop's file. SAMPLE (and VOICE): all of it, its slices in play laid over it, the one the pads chose
// in the track's colour. SLICE: that slice magnified (the window the controller keeps, ChopView), its
// start and end drawn across, the focused one solid, the neighbours' points dotted. A slice playing
// draws its playhead. `title` puts the file (SAMPLE) or the slice and its times (SLICE) on a line above.
void DrawChopFile(Gfx& g, const Controller& controller, Animator& animator, bool magnified, const Rect& area, bool title)
{
  const Host& host = controller.HostView();
  const std::size_t track = controller.State().track;
  const auto* engine = host.Engine(track);
  const auto sampler = host.Sampler().BuildUiState(track);
  const std::uint32_t now = animator.Now();
  const std::size_t picked = controller.ChopSlice();
  // Every point once a frame (a lookup by name each).
  std::array<int, synth::kChopPointCount> points{};
  for (std::size_t index = 0; index < points.size(); ++index)
    points[index] = EngineRaw(engine, synth::ChopParameterId(index / 2, index % 2 == 0 ? synth::ChopField::Start : synth::ChopField::End).c_str(), 0);
  const auto point = [&](std::size_t slice, synth::ChopField field) { return points[synth::ChopPointIndex(slice, field == synth::ChopField::End)]; };
  const auto seconds = [&](int position) {
    char text[32];
    const long long millis = sampler.sampleRate > 0 ? static_cast<long long>(sampler.frameCount) * position / synth::kChopPositionMax * 1000 / sampler.sampleRate : 0;
    std::snprintf(text, sizeof(text), "%lld.%03lld", millis / 1000, millis % 1000);
    return std::string(text);
  };
  const int start = point(picked, synth::ChopField::Start);
  const int end = point(picked, synth::ChopField::End);
  // The title: the file (SAMPLE), or the slice and where it is in the file (SLICE). Without a file there
  // is none (the waveform's line says so).
  if (title && sampler.hasSample && magnified)
  {
    const int x = g.Text(area.x + 2, area.y, "S" + std::to_string(picked + 1), TrackColor(track));
    g.TextFit(x + 6, area.y, area.x + area.width - x - 8, seconds(start) + "-" + seconds(end) + "S  " + seconds(end - start) + "S", kDim);
  }
  else if (title && sampler.hasSample)
  {
    const double length = static_cast<double>(sampler.frameCount) / static_cast<double>(std::max<std::uint32_t>(1, sampler.sampleRate));
    g.TextFit(area.x + 2, area.y, area.width - 4, sampler.sampleName + "  " + Seconds(length), kDim);
  }
  // Under the title a strip for the slices' numbers (SAMPLE) or the START and END tags (SLICE), so the
  // waveform below covers none of them.
  const int stripTop = title ? 9 : 0;
  const int graphTop = stripTop + 9;
  const Rect graph{area.x + 2, area.y + graphTop, magnified ? kChopWaveformWidth : area.width - 4, area.height - graphTop};
  const ChopWindow& window = controller.ChopView();
  const int first = magnified && window.last > window.first ? window.first : 0;
  const int last = magnified && window.last > window.first ? window.last : synth::kChopPositionMax;
  const auto xOf = [&](int position) {
    return graph.x + static_cast<int>(static_cast<long long>(position - first) * graph.width / std::max(1, last - first));
  };
  const auto visible = [&](int x) { return x >= graph.x && x < graph.x + graph.width; };
  g.HLine(graph.x, graph.y + graph.height / 2, graph.width, kShade);
  if (!sampler.hasSample)
  {
    // No file: NO SAMPLE on the waveform's line, large and blinking slowly, the line broken behind it.
    constexpr const char* kNoSample = "NO SAMPLE";
    const int width = Gfx::Measure(kNoSample, Font::Large);
    const int x = graph.x + (graph.width - width) / 2;
    const int y = graph.y + graph.height / 2 - 7;
    g.Fill(Rect{x - 4, y - 1, width + 8, 16}, kBlack);
    g.Text(x, y, kNoSample, (now / 600) % 2 ? kFaint : kDim, Font::Large);
    return;
  }
  // The slices behind the waveform: on SAMPLE every one in play, bands alternating, the chosen one in
  // the track's colour; on SLICE the chosen one, and the others' points dotted.
  const std::size_t slices = controller.ChopSliceCount();
  for (std::size_t slice = 0; slice < slices; ++slice)
  {
    const int from = std::max(graph.x, xOf(point(slice, synth::ChopField::Start)));
    const int to = std::min(graph.x + graph.width, xOf(point(slice, synth::ChopField::End)));
    if (slice == picked)
    {
      if (to > from) g.Dither(Rect{from, graph.y, to - from, graph.height}, TrackColor(track), 5);
      continue;
    }
    if (magnified)
    {
      for (const int x : {xOf(point(slice, synth::ChopField::Start)), xOf(point(slice, synth::ChopField::End))})
        if (visible(x)) g.DottedVLine(x, graph.y, graph.height, kFaint, 2);
      continue;
    }
    if (to > from && slice % 2 == 1) g.Dither(Rect{from, graph.y, to - from, graph.height}, kShade, 8);
  }
  std::array<std::uint8_t, 240> peaks{};
  const auto frameOf = [&](int position) {
    return static_cast<std::size_t>(static_cast<std::uint64_t>(sampler.frameCount) * static_cast<std::uint64_t>(position) / synth::kChopPositionMax);
  };
  const std::size_t columns = std::min<std::size_t>(peaks.size(), static_cast<std::size_t>(graph.width));
  if (host.Sampler().WaveformPeaks(track, frameOf(first), frameOf(last), peaks.data(), columns)) DrawPeaks(g, graph, peaks.data(), columns, kInk);
  if (magnified)
  {
    // START and END across the graph, the one ADD / SUB move solid and flagged; the focused one last,
    // over the other's tag when the slice is narrow.
    const std::uint8_t focus = controller.InstrumentFocus();
    for (const bool isEnd : {focus == 0, focus != 0})
    {
      const int x = xOf(isEnd ? end : start);
      if (!visible(x)) continue;
      const bool focused = focus == (isEnd ? 1 : 0);
      if (focused) g.VLine(x, area.y + stripTop, area.height - stripTop, kInk);
      else g.DottedVLine(x, graph.y, graph.height, kDim);
      // The tag on the slice's side of its line.
      const char* tag = isEnd ? "END" : "START";
      const int tagX = isEnd ? x - Gfx::Measure(tag) - 2 : x + 2;
      if (focused) g.Fill(Rect{tagX - 1, area.y + stripTop, Gfx::Measure(tag) + 2, 8}, kInk);
      g.Text(tagX, area.y + stripTop + 1, tag, focused ? kBlack : kDim);
    }
  }
  else
  {
    // Slice numbers along the top where there is room for them.
    for (std::size_t slice = 0; slice < slices; ++slice)
    {
      const int from = xOf(point(slice, synth::ChopField::Start));
      const int to = xOf(point(slice, synth::ChopField::End));
      const std::string number = std::to_string(slice + 1);
      if (to - from >= Gfx::Measure(number) + 2 || slice == picked)
      {
        if (slice == picked) g.Fill(Rect{from, area.y + stripTop, Gfx::Measure(number) + 2, 8}, TrackColor(track));
        g.Text(from + 1, area.y + stripTop + 1, number, slice == picked ? kBlack : kDim);
      }
      if (visible(from) && from > graph.x) g.VLine(from, graph.y, graph.height, slice == picked ? kInk : kFaint);
    }
  }
  const std::int32_t playhead = host.ChopPlayhead(track);
  if (playhead >= 0 && sampler.frameCount > 0)
  {
    const int x = xOf(static_cast<int>(static_cast<long long>(playhead) * synth::kChopPositionMax / sampler.frameCount));
    if (visible(x)) g.VLine(x, graph.y, graph.height, kPlay);
  }
}

// MACRO (Plaits): what each model is and what its three macro controls and its AUX output do there
// (Library/third_party/eurorack/plaits/dsp/engine*/*_engine.cc), for the OSC page. Words of at most
// eight letters: they share a line with the control's tag and its bar.
struct PlaitsModelText {
  const char* what;
  const char* harmonics;
  const char* timbre;
  const char* morph;
  const char* aux;
};
constexpr std::array<PlaitsModelText, synth::kPlaitsModelCount> kPlaitsModelTexts{{
    {"ANALOG WAVES + FILTER", "RESO", "CUTOFF", "SHAPE", "HIGHPASS"},
    {"PHASE DISTORTION", "RATIO", "AMOUNT", "ASYM", "UNSYNCED"},
    {"6-OP FM BANK A", "PATCH", "BRIGHT", "ENVELOPE", "= OUT"},
    {"6-OP FM BANK B", "PATCH", "BRIGHT", "ENVELOPE", "= OUT"},
    {"6-OP FM BANK C", "PATCH", "BRIGHT", "ENVELOPE", "= OUT"},
    {"WAVE TERRAIN", "TERRAIN", "RADIUS", "OFFSET", "SINE"},
    {"STRING MACHINE", "CHORD", "FILTER", "WAVES", "RIGHT"},
    {"CHIPTUNE ARPEGGIO", "CHORD", "ARP", "PULSE", "BASS"},
    {"PAIR OF ANALOG WAVES", "DETUNE", "SQUARE", "SAW", "SYNC"},
    {"WAVESHAPER + FOLDER", "CURVE", "FOLD", "ASYM", "FOLD 2"},
    {"2-OPERATOR FM", "RATIO", "INDEX", "FEEDBACK", "SUB"},
    {"GRANULAR FORMANTS", "RATIO", "FORMANT", "WIDTH", "FILTERED"},
    {"HARMONIC OSCILLATOR", "BUMPS", "CENTER", "PEAK", "DRAWBAR"},
    {"WAVETABLE", "BANK", "ROW", "COLUMN", "LO-FI"},
    {"CHORDS", "CHORD", "INVERT", "WAVES", "ROOT"},
    {"VOWELS AND SPEECH", "BANK", "SPECIES", "PHONEME", "SOURCE"},
    {"GRANULAR CLOUD", "SPREAD", "DENSITY", "GRAIN", "SINES"},
    {"FILTERED NOISE", "LP > HP", "CLOCK", "RESO", "2 BANDS"},
    {"PARTICLE NOISE", "RANDOM", "DENSITY", "FILTER", "DUST"},
    {"INHARMONIC STRING", "MATERIAL", "BRIGHT", "DECAY", "EXCITER"},
    {"MODAL RESONATOR", "MATERIAL", "BRIGHT", "DECAY", "EXCITER"},
    {"ANALOG BASS DRUM", "PUNCH", "TONE", "DECAY", "SYNTH"},
    {"ANALOG SNARE DRUM", "SNAPPY", "TONE", "DECAY", "SYNTH"},
    {"ANALOG HI-HAT", "NOISE", "TONE", "DECAY", "RING"},
}};

int PlaitsModel(const synth::ISynthEngine* engine)
{
  return std::clamp(EngineRaw(engine, "osc.model", 8), 0, static_cast<int>(synth::kPlaitsModelCount) - 1);
}

// MACRO OSC: what the model is (and how many voices the track got), its three macro controls as bars
// with what each does in this model, and how much of the AUX output is in the sound. The bars take the
// colour of activity while the track sounds.
void DrawPlaitsOsc(Gfx& g, const Controller& controller, Animator& animator, const Rect& area)
{
  const Host& host = controller.HostView();
  const std::size_t track = controller.State().track;
  const auto* engine = host.Engine(track);
  const PlaitsModelText& text = kPlaitsModelTexts[static_cast<std::size_t>(PlaitsModel(engine))];
  const int voices = host.PlaitsVoices(track);
  const std::string room = voices < 0 ? std::string("NO MEMORY") : voices > 0 ? std::to_string(voices) + (voices == 1 ? " VOICE" : " VOICES") : std::string();
  const int roomWidth = room.empty() ? 0 : Gfx::Measure(room);
  g.TextFit(area.x + 2, area.y, area.width - roomWidth - 10, text.what, kInk);
  if (!room.empty()) g.Text(area.x + area.width - roomWidth - 2, area.y, room, voices < 0 ? kRec : kFaint);
  struct Row { const char* tag; const char* meaning; const char* id; };
  const std::array<Row, 3> rows{{{"HARM", text.harmonics, "osc.harmonics"}, {"TIMBRE", text.timbre, "osc.timbre"}, {"MORPH", text.morph, "osc.morph"}}};
  const Color live = host.TrackActivity(track) > 0.02f ? kTab : kInk;
  constexpr int kMeaningX = 44;
  constexpr int kBarX = 98;
  for (std::size_t index = 0; index < rows.size(); ++index)
  {
    const int y = area.y + 11 + static_cast<int>(index) * 10;
    g.Text(area.x + 2, y, rows[index].tag, kDim);
    g.Text(area.x + kMeaningX, y, rows[index].meaning, kInk);
    widgets::LevelBar(g, Rect{area.x + kBarX, y + 1, area.width - kBarX - 2, 5}, Glide(animator, track, engine, rows[index].id, 0.5f), live, kFaint);
  }
  // OUT and AUX, mixed by the slider (0 OUT alone, 127 AUX alone); AUX says what it is in this model.
  const int mixY = area.y + 42;
  const std::string aux = std::string("AUX ") + text.aux;
  const int auxX = area.x + area.width - Gfx::Measure(aux) - 2;
  g.Text(area.x + 2, mixY, "OUT", kDim);
  g.Text(auxX, mixY, "AUX", kDim);
  g.Text(auxX + Gfx::Measure("AUX "), mixY, text.aux, kInk);
  const Rect balance{area.x + 26, mixY + 1, auxX - (area.x + 26) - 6, 5};
  g.Dither(balance, kFaint, 4);
  g.VLine(balance.x + balance.width / 2, balance.y + 1, balance.height - 2, kDim);
  const int knob = balance.x + static_cast<int>(std::lround(Glide(animator, track, engine, "osc.aux") * static_cast<float>(balance.width - 5)));
  g.Fill(Rect{knob, balance.y - 1, 5, 7}, kInk);
}

// The gate's (or the model's own) envelope over a note: `times` and `levels` as widgets::Envelope takes
// them, the key held for the first `keyFraction` of it (0: a strike, the key's length does not count).
void DrawPlaitsNote(Gfx& g, const Rect& graph, const std::array<float, 5>& times, const std::array<float, 5>& levels, float keyFraction,
                    Color color, float activity, std::uint32_t now)
{
  widgets::Envelope(g, graph, times, levels, color);
  // The key under it: held through the bar, or a strike at the start.
  const int keyY = graph.y + graph.height + 5;
  g.Text(graph.x, keyY - 2, "KEY", kDim);
  const int keyX = graph.x + Gfx::Measure("KEY") + 4;
  const int keyRight = graph.x + graph.width;
  g.DottedHLine(keyX, keyY + 1, keyRight - keyX, kFaint);
  if (keyFraction > 0.0f)
    g.Fill(Rect{keyX, keyY, std::max(2, static_cast<int>(keyFraction * static_cast<float>(keyRight - graph.x)) - (keyX - graph.x)), 3}, kDim);
  else g.Fill(Rect{keyX, keyY - 1, 2, 5}, kDim);
  // While the track sounds, a play head runs along it.
  if (activity > 0.02f)
  {
    const float position = std::fmod(static_cast<float>(now) / 900.0f, 1.0f);
    g.VLine(graph.x + static_cast<int>(position * static_cast<float>(graph.width)), graph.y, graph.height, kTab);
  }
}

// MACRO LPG: Plaits' low-pass gate over a note, held open by the key (GATE: ATTACK up, DECAY after the
// key goes up) or struck (PING: DECAY is all of it). A model with an envelope of its own leaves the gate
// out: the page says so and draws what that model does instead, dimmed.
void DrawPlaitsGate(Gfx& g, const Controller& controller, Animator& animator, const Rect& area)
{
  const Host& host = controller.HostView();
  const std::size_t track = controller.State().track;
  const auto* engine = host.Engine(track);
  const int model = PlaitsModel(engine);
  const bool ping = EngineRaw(engine, "lpg.mode") == synth::kPlaitsEnvelopePing;
  const float attack = Glide(animator, track, engine, "lpg.attack");
  const float decay = Glide(animator, track, engine, "lpg.decay", 0.5f);
  const float colour = Glide(animator, track, engine, "lpg.colour", 0.5f);
  const float activity = host.TrackActivity(track);
  const Rect graph{area.x + 2, area.y + 20, area.width - 4, area.height - 30};
  // A held note: up by ATTACK, open while held, closed by DECAY. A strike: DECAY all of it.
  const std::array<float, 5> heldTimes{{0.03f + attack, 0.02f, 0.02f, 0.45f, 0.06f + decay}};
  const std::array<float, 5> heldLevels{{1.0f, 1.0f, 1.0f, 1.0f, 0.0f}};
  const std::array<float, 5> struckTimes{{0.02f, 0.02f, 0.08f + decay, 0.45f, 0.02f}};
  const std::array<float, 5> struckLevels{{1.0f, 1.0f, 0.0f, 0.0f, 0.0f}};
  const auto keyHeld = [](const std::array<float, 5>& times) {
    float total = 0.0f, held = 0.0f;
    for (std::size_t index = 0; index < times.size(); ++index)
    {
      total += std::max(0.02f, times[index]);
      if (index < 4) held += std::max(0.02f, times[index]);
    }
    return held / total;
  };
  if (synth::PlaitsModelHasOwnEnvelope(model))
  {
    // In GATE mode a key let go damps these (the chip's voices in both modes): DECAY is that release.
    const bool damps = model == 7 || (model >= 19 && !ping);
    const char* how = model <= 4 ? "PATCH ENVELOPES FOLLOW THE KEY" : model == 7 ? "ENVELOPE: MOD TIMBRE; KEY UP DAMPS"
                                                                     : damps ? "KEY UP DAMPS IT AT DECAY'S RATE" : "IT RINGS OUT: MORPH IS ITS DECAY";
    g.TextFit(area.x + 2, area.y, area.width - 4, std::string(synth::kPlaitsModelNames[static_cast<std::size_t>(model)]) + ": OWN ENVELOPE, NO GATE", kInk);
    g.TextFit(area.x + 2, area.y + 9, area.width - 4, how, kDim);
    if (model <= 4) DrawPlaitsNote(g, graph, {{0.04f, 0.12f, 0.1f, 0.4f, 0.3f}}, {{1.0f, 0.7f, 0.6f, 0.6f, 0.0f}}, 0.66f, kDim, activity, animator.Now());
    else if (damps) DrawPlaitsNote(g, graph, {{0.02f, 0.3f, 0.12f, 0.02f, 0.04f + 0.3f * decay}}, {{1.0f, 0.45f, 0.3f, 0.3f, 0.0f}}, 0.7f, kDim, activity, animator.Now());
    else DrawPlaitsNote(g, graph, {{0.02f, 0.3f, 0.4f, 0.2f, 0.02f}}, {{1.0f, 0.4f, 0.1f, 0.0f, 0.0f}}, 0.0f, kDim, activity, animator.Now());
    return;
  }
  g.Text(area.x + 2, area.y, ping ? "PING: EACH NOTE STRIKES THE GATE" : "GATE: OPEN WHILE THE KEY IS HELD", kInk);
  // COLOUR: how much of the gate is a filter (closing, it darkens) and how much a plain amplifier.
  const int colourY = area.y + 9;
  g.Text(area.x + 2, colourY, "FILTER", kDim);
  const int vcaX = area.x + area.width - Gfx::Measure("VCA") - 2;
  g.Text(vcaX, colourY, "VCA", kDim);
  const Rect colourBar{area.x + 2 + Gfx::Measure("FILTER") + 6, colourY + 1, vcaX - (area.x + 2 + Gfx::Measure("FILTER") + 6) - 6, 5};
  g.Dither(colourBar, kFaint, 4);
  const int knob = colourBar.x + static_cast<int>(std::lround(colour * static_cast<float>(colourBar.width - 5)));
  g.Fill(Rect{knob, colourBar.y - 1, 5, 7}, kInk);
  if (ping) DrawPlaitsNote(g, graph, struckTimes, struckLevels, 0.0f, kInk, activity, animator.Now());
  else DrawPlaitsNote(g, graph, heldTimes, heldLevels, keyHeld(heldTimes), kInk, activity, animator.Now());
}

// MACRO MOD: the internal envelope (struck at every note, its length DECAY's) and how far it moves
// pitch, TIMBRE and MORPH, either way: each row draws the control's way over a note, from where the
// envelope throws it back to its knob (TIMBRE's and MORPH's on OSC; the note's pitch, the middle),
// the swing filled in. Plaits' attenuverters are gentle near the middle (voice.cc, ApplyModulations),
// and so is the drawing. Two models read two of them as something else.
void DrawPlaitsMod(Gfx& g, const Controller& controller, Animator& animator, const Rect& area)
{
  const Host& host = controller.HostView();
  const std::size_t track = controller.State().track;
  const auto* engine = host.Engine(track);
  const int model = PlaitsModel(engine);
  const float decay = Glide(animator, track, engine, "lpg.decay", 0.5f);
  const char* line = model == 15 ? "SPEECH: PROSODY / TIMBRE / SPEED" : model == 7 ? "CHIP: TIMBRE SETS ITS ENVELOPE" : "ENV > PITCH / TIMBRE / MORPH";
  g.TextFit(area.x + 2, area.y, area.width - 4, line, kDim);
  struct Row { const char* tag; const char* amount; const char* base; };
  const std::array<Row, 3> rows{{{"PITCH", "mod.frequency", nullptr}, {"TIMBRE", "mod.timbre", "osc.timbre"}, {"MORPH", "mod.morph", "osc.morph"}}};
  const float activity = host.TrackActivity(track);
  const float sweep = activity > 0.02f ? std::fmod(static_cast<float>(animator.Now()) / 900.0f, 1.0f) : -1.0f;
  // The envelope's time constant across a lane: a click at DECAY 0, most of the lane at its top.
  const float length = 0.03f + 0.6f * decay * decay;
  constexpr int kGraphX = 44;
  const int rowHeight = (area.height - 12) / 3;
  for (std::size_t index = 0; index < rows.size(); ++index)
  {
    const Row& row = rows[index];
    const Rect lane{area.x + kGraphX, area.y + 11 + static_cast<int>(index) * rowHeight, area.width - kGraphX - 2, rowHeight - 4};
    const float amount = Glide(animator, track, engine, row.amount, 0.5f) * 2.0f - 1.0f;
    const float shaped = amount * std::max(std::fabs(amount) - 0.05f, 0.05f) * 1.05f;
    const bool moves = std::fabs(amount) > 0.01f;
    g.Text(area.x + 2, lane.y + 1, row.tag, kDim);
    g.Text(area.x + 2, lane.y + 10, engine != nullptr ? engine->DescribeParameterValue(row.amount) : std::string("0"), moves ? kInk : kFaint);
    g.Dither(lane, kShade, 4);
    const float base = row.base != nullptr ? Glide(animator, track, engine, row.base, 0.5f) : 0.5f;
    const auto toY = [&](float value01) { return lane.y + lane.height - 1 - static_cast<int>(std::clamp(value01, 0.0f, 1.0f) * static_cast<float>(lane.height - 1)); };
    const int baseY = toY(base);
    g.DottedHLine(lane.x, baseY, lane.width, kFaint);
    int previousY = baseY;
    for (int column = 0; column < lane.width; ++column)
    {
      const float t = static_cast<float>(column) / static_cast<float>(lane.width - 1);
      const float envelope = std::exp(-t / length);
      // Pitch: up to four octaves either way at full depth, on the envelope squared (as voice.cc);
      // TIMBRE and MORPH: from the knob by the envelope, within their range.
      const float value01 = row.base == nullptr ? 0.5f + 0.5f * shaped * envelope * envelope : base + shaped * envelope;
      const int y = toY(value01);
      if (y != baseY) g.Dither(Rect{lane.x + column, std::min(y, baseY), 1, std::abs(y - baseY) + 1}, kInk, kDitherFill);
      g.VLine(lane.x + column, std::min(previousY, y), std::abs(previousY - y) + 1, moves ? kInk : kFaint);
      previousY = y;
    }
    // How far it goes at the strike: semitones for the pitch, knob values for the others.
    if (moves)
    {
      char reach[24];
      if (row.base == nullptr) std::snprintf(reach, sizeof(reach), "%+.1f ST", static_cast<double>(shaped * 48.0f));
      else
        std::snprintf(reach, sizeof(reach), "%d > %d", static_cast<int>(std::lround(base * 127.0f)),
                      static_cast<int>(std::lround(std::clamp(base + shaped, 0.0f, 1.0f) * 127.0f)));
      const int width = Gfx::Measure(reach);
      g.Fill(Rect{lane.x + lane.width - width - 3, lane.y, width + 3, 8}, kBlack);
      g.Text(lane.x + lane.width - width - 1, lane.y + 1, reach, kDim);
    }
    if (sweep >= 0.0f) g.VLine(lane.x + static_cast<int>(sweep * static_cast<float>(lane.width - 1)), lane.y, lane.height, kTab);
  }
}

// A page of a vocal track's word table (Controller::WordPickerActive) as the pads lie, in `area`: a
// cell per pad, the word the table would change inverse, a pad singing in the track's colour.
void DrawWordTable(Gfx& g, const Controller& controller, const Rect& area)
{
  const synth::VocalSynthEngine* vocal = controller.ActiveVocal();
  if (vocal == nullptr) return;
  const synth::vocal::Pack& pack = vocal->Pack();
  const int current = controller.WordPickCurrent();
  const std::size_t page = controller.WordPickPage();
  const std::size_t track = controller.State().track;
  const int columnWidth = area.width / static_cast<int>(kPadColumns);
  const int rowHeight = area.height / static_cast<int>(kRows);
  for (std::size_t row = 0; row < kRows; ++row)
    for (std::size_t column = 0; column < kPadColumns; ++column)
    {
      const std::size_t entry = page * Controller::kWordPickPadCount + row * kPadColumns + column;
      const Rect cell{area.x + static_cast<int>(column) * columnWidth, area.y + static_cast<int>(row) * rowHeight, columnWidth - 2, rowHeight - 2};
      if (entry >= pack.EntryCount())
      {
        g.Pixel(cell.x + cell.width / 2, cell.y + cell.height / 2, kShade);
        continue;
      }
      const bool chosen = static_cast<int>(entry) == current;
      const bool sung = controller.IsPadDown(row, kPadFirstColumn + column);
      if (sung) g.Fill(cell, TrackColor(track));
      else if (chosen) g.Fill(cell, kInk);
      else g.Stroke(cell, kFaint);
      // A glyph is 5 pixels and a gap, so four fit inside the frame (the last gap falls on it); a longer
      // name takes a second line where the cell is tall enough (the table over the whole screen), else
      // it is cut.
      const std::string_view name = pack.EntryNameAt(static_cast<unsigned>(entry));
      const Color ink = sung || chosen ? kBlack : kInk;
      const int inner = cell.width - 1;
      const std::size_t perLine = static_cast<std::size_t>(std::max(1, inner / Gfx::Advance(Font::Micro)));
      const auto line = [&](std::string_view text, int y) {
        const int width = std::min(inner, Gfx::Measure(text));
        g.TextFit(cell.x + 1 + (inner - width) / 2, y, inner, text, ink);
      };
      if (name.size() > perLine && cell.height >= 17)
      {
        const int top = cell.y + (cell.height - 16) / 2;
        line(name.substr(0, perLine), top);
        line(name.substr(perLine), top + 9);
      }
      else line(name, cell.y + (cell.height - 7) / 2);
    }
}

// Vocal LYRIC: the lyric above, on the GRID's 4 x 4 in its order (a word per key, the next one sung
// framed green, a key held inverse, then a "+" where the pads add), the pads' word table below.
void DrawLyric(Gfx& g, const Controller& controller, const Rect& area)
{
  const synth::VocalSynthEngine* vocal = controller.ActiveVocal();
  if (vocal == nullptr) return;
  const UiState& state = controller.State();
  const std::size_t length = vocal->LyricLength();
  const std::size_t next = controller.LyricNext();
  constexpr int kGap = 2;
  constexpr int kRowHeight = 10;
  const int cellWidth = (area.width - 3 * kGap) / 4;
  for (std::size_t index = 0; index < kGridCount; ++index)
  {
    const Rect cell{area.x + static_cast<int>(index % 4) * (cellWidth + kGap), area.y + static_cast<int>(index / 4) * (kRowHeight + 1), cellWidth, kRowHeight};
    if (index > length || index >= synth::kLyricLength)
    {
      g.Pixel(cell.x + cell.width / 2, cell.y + cell.height / 2, kShade);
      continue;
    }
    if (index == length)
    {
      g.DottedHLine(cell.x, cell.y, cell.width, kFaint);
      g.DottedHLine(cell.x, cell.y + cell.height - 1, cell.width, kFaint);
      g.TextAligned(cell, "+", kDim, Font::Micro, Align::Center);
      continue;
    }
    const bool held = state.gridDown[index] && controller.LyricPageActive();
    const bool isNext = index == next;
    if (held) g.Fill(cell, kInk);
    else g.Stroke(cell, isNext ? kPlay : kFaint);
    const int x = g.Text(cell.x + 2, cell.y + 2, std::to_string(index + 1), held ? kBlack : (isNext ? kPlay : kDim), Font::Micro);
    g.TextFit(x + 3, cell.y + 2, cell.x + cell.width - x - 4, vocal->WordName(vocal->LyricWord(index)), held ? kBlack : kInk, Font::Micro);
  }
  // What the pads do now, and the table's page.
  const int infoY = area.y + 4 * (kRowHeight + 1) + 2;
  const int held = controller.LyricPlaceHeld();
  const std::string doing = held >= 0                       ? "PADS CHANGE " + std::to_string(held + 1)
                            : length == 0                   ? std::string("EMPTY - PADS ADD WORDS")
                            : length >= synth::kLyricLength ? std::string("FULL - HOLD A WORD TO CHANGE IT")
                                                            : "PADS ADD " + std::to_string(length + 1);
  g.Text(area.x, infoY, doing, held >= 0 ? kCtrl : kDim);
  if (const std::size_t pages = controller.WordPickPageCount(); pages > 1)
  {
    const std::string count = std::to_string(controller.WordPickPage() + 1) + "/" + std::to_string(pages);
    g.Text(area.x + area.width - Gfx::Measure(count), infoY, count, kFn);
  }
  const int tableTop = infoY + 10;
  DrawWordTable(g, controller, Rect{area.x, tableTop, area.width + 2, area.y + area.height - tableTop + 2});
}

void DrawGraphic(Gfx& g, const Controller& controller, Animator& animator, const InstrumentPage& page)
{
  const Host& host = controller.HostView();
  const UiState& state = controller.State();
  const std::size_t track = state.track;
  const std::uint32_t now = animator.Now();
  const auto* engine = host.Engine(track);
  const Rect area = CellSpan(page.area.row, page.area.column, page.area.rows, page.area.columns);
  const float activity = host.TrackActivity(track);
  switch (page.graphic)
  {
    case PageGraphic::Voice:
      DrawVoice(g, controller, animator, area);
      break;
    case PageGraphic::Algorithm:
      widgets::Dx7Algorithm(g, Rect{area.x + 4, area.y, area.width - 8, area.height}, EngineRaw(engine, "global.algorithm", 1), 0,
                            EngineRaw(engine, "global.feedback"), activity, now);
      break;
    case PageGraphic::OperatorEnvelope:
    {
      // DX7 envelope: R1..R3 climb to L1..L3, L3 holds while the key is down, R4 returns to L4.
      // Higher rates are shorter segments; the graph is scaled by the operator output.
      const std::string prefix = "op" + std::to_string(page.op) + ".";
      auto value = [&](const char* id, float fallback = 0.0f) { return Glide(animator, track, engine, (prefix + id).c_str(), fallback); };
      const float output = 0.25f + 0.75f * value("output", 1.0f);
      const std::array<float, 4> levels{{value("level1", 1.0f), value("level2", 0.9f), value("sustain"), value("level4")}};
      const std::array<float, 4> rates{{value("attack"), value("decay"), value("rate3", 0.5f), value("release")}};
      float previous = levels[3];
      std::array<float, 5> times{};
      for (std::size_t segment = 0; segment < 3; ++segment)
      {
        times[segment] = (0.06f + (1.0f - rates[segment])) * (0.15f + std::fabs(levels[segment] - previous));
        previous = levels[segment];
      }
      times[3] = 0.35f;
      times[4] = (0.06f + (1.0f - rates[3])) * (0.15f + std::fabs(levels[2] - levels[3]));
      const bool carrier = widgets::Dx7IsCarrier(EngineRaw(engine, "global.algorithm", 1), page.op);
      const Rect graph{area.x + 2, area.y + 2, area.width - 30, area.height - 5};
      widgets::Envelope(g, graph, times, {{levels[0] * output, levels[1] * output, levels[2] * output, levels[2] * output, levels[3] * output}},
                        carrier ? kInk : kDim);
      // Operator tag: number, and whether it is heard (carrier) or modulates another operator.
      const Rect tag{area.x + area.width - 26, area.y + 2, 26, area.height - 4};
      g.Text(tag.x + 2, tag.y + 1, "OP" + std::to_string(page.op), kInk);
      g.Text(tag.x + 2, tag.y + 11, carrier ? "CAR" : "MOD", carrier ? kPlay : kDim);
      if (carrier && activity > 0.02f) g.Dither(Rect{tag.x, tag.y + 19, 22, 2}, kPlay, static_cast<int>(4.0f + activity * 12.0f));
      break;
    }
    case PageGraphic::OperatorLevels:
    {
      // Six operator outputs: carriers (heard) solid, modulators (timbre) dithered.
      const int algorithm = EngineRaw(engine, "global.algorithm", 1);
      g.Text(area.x + 2, area.y, "ALG " + std::to_string(algorithm), kDim);
      g.Text(area.x + area.width - Gfx::Measure("SOLID=HEARD") - 2, area.y, "SOLID=HEARD", kFaint);
      const int barWidth = (area.width - 4 - 5 * 6) / 6;
      const Rect bars{area.x + 2, area.y + 10, area.width - 4, area.height - 20};
      for (int op = 1; op <= 6; ++op)
      {
        const bool carrier = widgets::Dx7IsCarrier(algorithm, op);
        const float level = Glide(animator, track, engine, ("op" + std::to_string(op) + ".output").c_str());
        const int x = bars.x + (op - 1) * (barWidth + 6);
        const int height = std::max(1, static_cast<int>(level * static_cast<float>(bars.height)));
        g.Dither(Rect{x, bars.y, barWidth, bars.height}, kFaint, 2);
        const float flicker = carrier && activity > 0.02f ? activity * (0.5f + 0.5f * std::sin(static_cast<float>(now) / 40.0f + static_cast<float>(op))) : 0.0f;
        g.Dither(Rect{x, bars.y + bars.height - height, barWidth, height}, carrier ? kInk : kDim,
                 carrier ? kDitherSolid - static_cast<int>(flicker * 4.0f) : kDitherLevelOn - 4);
        g.HLine(x, bars.y + bars.height - height, barWidth, carrier ? kInk : kDim);
        const std::string label = std::to_string(op) + (carrier ? "C" : "M");
        g.Text(x + (barWidth - Gfx::Measure(label)) / 2, bars.y + bars.height + 2, label, carrier ? kInk : kDim);
      }
      break;
    }
    case PageGraphic::Adsr:
    {
      // WAVE's second envelope has a page of its own (op 2).
      const bool second = page.op == 2;
      const float sustain = Glide(animator, track, engine, second ? "env2.sustain" : "env.sustain");
      widgets::Envelope(g, Rect{area.x + 2, area.y + 4, area.width - 4, area.height - 6},
                        {{0.05f + Glide(animator, track, engine, second ? "env2.attack" : "env.attack"),
                          0.05f + Glide(animator, track, engine, second ? "env2.decay" : "env.decay"), 0.02f, 0.7f,
                          0.05f + Glide(animator, track, engine, second ? "env2.release" : "env.release")}},
                        {{1.0f, sustain, sustain, sustain, 0.0f}}, kInk);
      // While notes sound, a play head runs along the envelope.
      if (activity > 0.02f)
      {
        const float position = std::fmod(static_cast<float>(now) / 900.0f, 1.0f);
        g.VLine(area.x + 2 + static_cast<int>(position * static_cast<float>(area.width - 4)), area.y + 4, area.height - 6, kTab);
      }
      break;
    }
    case PageGraphic::Filter:
    {
      const bool sampler = host.EngineKind(track) == synth::SynthEngineKind::Sampler;
      // The SoundFont's TONE page: how far the track closes the patch's own filter.
      const bool font = host.EngineKind(track) == synth::SynthEngineKind::SoundFont;
      const float cutoff = Glide(animator, track, engine, font ? "tone.cutoff" : sampler ? "filter.cutoff" : "vcf.cutoff", 1.0f);
      const float resonance = Glide(animator, track, engine, font ? "tone.reso" : sampler ? "filter.resonance" : "vcf.resonance");
      // Resonance shimmers while the track sounds.
      const float shimmer = activity > 0.02f ? 0.04f * std::sin(static_cast<float>(now) / 45.0f) * activity : 0.0f;
      // WAVE has four types (its TYPE: LP24, LP12, BP, HP), the others a 24 dB lowpass.
      const auto shape = host.EngineKind(track) == synth::SynthEngineKind::Wave
                             ? static_cast<widgets::FilterShape>(std::clamp(EngineRaw(engine, "vcf.type"), 0, 3))
                             : widgets::FilterShape::Lowpass24;
      widgets::FilterCurve(g, Rect{area.x + 2, area.y + 4, area.width - 4, area.height - 6}, cutoff, std::max(0.0f, resonance + shimmer), kInk, shape);
      break;
    }
    case PageGraphic::Oscillator:
    {
      // A running oscilloscope: the waveform scrolls, faster while the track sounds.
      const float speed = activity > 0.02f ? 1.0f / 380.0f : 1.0f / 2400.0f;
      const float phase = std::fmod(static_cast<float>(now) * speed, 1.0f);
      const bool pulse = EngineRaw(engine, "dco.pulse", 1) != 0;
      widgets::OscillatorScope(g, Rect{area.x + 2, area.y + 2, area.width - 4, area.height - 4}, EngineRaw(engine, "dco.saw", 1) != 0,
                               pulse ? Glide(animator, track, engine, "dco.pwm") : -1.0f, Glide(animator, track, engine, "dco.sub"),
                               Glide(animator, track, engine, "dco.noise"), Glide(animator, track, engine, "lfo.rate"),
                               activity > 0.02f ? kTab : kInk, phase);
      break;
    }
    case PageGraphic::Lfo:
    {
      // The LFO itself: shape, speed (cycles across the graph) and the delayed fade-in; it scrolls
      // at a speed that follows the rate.
      const bool dx7 = host.EngineKind(track) == synth::SynthEngineKind::Dx7;
      const bool waveEngine = host.EngineKind(track) == synth::SynthEngineKind::Wave;
      const float rate = Glide(animator, track, engine, dx7 ? "global.lfo_speed" : "lfo.rate");
      const float delay = dx7 ? 0.0f : 0.6f * Glide(animator, track, engine, "lfo.delay");
      // How far it reaches: the largest of its amounts (a quarter at least, so the shape still reads).
      const float depth = dx7 ? std::max(0.25f, std::max(Glide(animator, track, engine, "global.lfo_pitch"), Glide(animator, track, engine, "global.lfo_amp")))
                          : waveEngine ? std::max({0.25f, Glide(animator, track, engine, "lfo.pitch"), Glide(animator, track, engine, "pos.lfo"),
                                                   Glide(animator, track, engine, "vcf.lfo")})
                                       : 1.0f;
      // WAVE's shapes (TRI, SINE, SAW, SQR) in the widget's order.
      static constexpr std::array<int, 4> kWaveLfoShapes{{0, 4, 1, 3}};
      const int wave = dx7 ? EngineRaw(engine, "global.lfo_wave")
                           : waveEngine ? kWaveLfoShapes[static_cast<std::size_t>(std::clamp(EngineRaw(engine, "lfo.wave"), 0, 3))] : 0;
      const float cycles = 1.0f + rate * 7.0f;
      const float phase = std::fmod(static_cast<float>(now) * (0.0002f + rate * 0.0012f), 1.0f);
      const Rect graph{area.x + 2, area.y + 9, area.width - 4, area.height - 11};
      g.Text(area.x + 2, area.y, dx7 ? "LFO > PITCH / AMP" : waveEngine ? "LFO > PITCH / POS / VCF" : "LFO > DCO / VCF", kDim);
      widgets::LfoShape(g, graph, wave, cycles, delay, depth, phase, activity > 0.02f ? kTab : kInk);
      break;
    }
    case PageGraphic::WaveShape:
    {
      // A WAVE oscillator's wave as AMY plays it at POS: two cycles about a centre line, filled towards
      // it and drawn solid (as HERA's scope), running while the track sounds. Under it the POS scale of
      // a wavetable (or the width of a pulse): where POS is, how far envelope 2 takes it (a line) and the
      // LFO (a band around it).
      const bool second = page.op == 2;
      const int wave = EngineRaw(engine, second ? "osc2.wave" : "osc1.wave") - (second ? 1 : 0);
      const Rect graph{area.x + 2, area.y + 10, area.width - 4, area.height - 17};
      const int mid = graph.y + graph.height / 2;
      g.DottedHLine(graph.x, mid, graph.width, kFaint, 3);
      if (wave < 0)
      {
        // The second oscillator OFF: nothing of it plays (MIX does nothing either).
        const int width = Gfx::Measure("OSC 2 OFF", Font::Small) + 8;
        g.Fill(Rect{graph.x + (graph.width - width) / 2, mid - 5, width, 11}, kBlack);
        g.TextAligned(Rect{graph.x, mid - 5, graph.width, 10}, "OSC 2 OFF", kDim, Font::Small, Align::Center);
        break;
      }
      const bool table = wave < synth::wave::kWavetableCount;
      const bool pulse = wave == synth::wave::kPulse;
      const float position = Glide(animator, track, engine, second ? "osc2.position" : "osc1.position");
      // What it is, on the line above: the table and its cycle, the pulse's width, or the shape.
      std::string title = synth::wave::kWaveNames[static_cast<std::size_t>(std::clamp(wave, 0, synth::wave::kWaveCount - 1))];
      if (table) title += "  CYCLE " + std::to_string(1 + static_cast<int>(std::lround(position * 63.0f))) + "/64";
      else if (pulse) title += "  WIDTH " + std::to_string(static_cast<int>(std::lround(50.0f - 45.0f * position))) + "%";
      g.TextFit(area.x + 2, area.y, area.width - 60, title, kDim);
      const int unison = second ? 1 : EngineRaw(engine, "osc1.unison", 1);
      if (unison > 1)
      {
        const std::string copies = "UNISON X" + std::to_string(unison);
        g.Text(area.x + area.width - Gfx::Measure(copies) - 2, area.y, copies, TrackColor(track));
      }
      std::array<std::int8_t, 64> cycle{};
      host.WaveCycle(wave, position, cycle.data(), cycle.size());
      const Color color = activity > 0.02f ? kTab : kInk;
      const int reach = graph.height / 2 - 1;
      const float phase = activity > 0.02f ? std::fmod(static_cast<float>(now) / 380.0f, 1.0f) : 0.0f;
      int previous = mid;
      for (int column = 0; column < graph.width; ++column)
      {
        const float at = (2.0f * static_cast<float>(column) / static_cast<float>(graph.width) + phase) * static_cast<float>(cycle.size());
        const int y = mid - cycle[static_cast<std::size_t>(at) % cycle.size()] * reach / 127;
        if (y != mid) g.Dither(Rect{graph.x + column, std::min(y, mid), 1, std::abs(y - mid)}, color, kDitherFill);
        if (column > 0) g.Line(graph.x + column - 1, previous, graph.x + column, y, color);
        previous = y;
      }
      if (!table && !pulse) break;
      const Rect scale{graph.x, area.y + area.height - 4, graph.width, 3};
      const auto xOf = [&](float place) { return scale.x + static_cast<int>(std::clamp(place, 0.0f, 1.0f) * static_cast<float>(scale.width - 3)); };
      g.DottedHLine(scale.x, scale.y + 1, scale.width, kFaint, 2);
      // The LFO swings POS half the table, or the whole width of a pulse (WaveOscillatorNoLock).
      const float lfo = Glide(animator, track, engine, "pos.lfo") * (table ? 0.5f : 1.0f);
      if (lfo > 0.0f) g.Dither(Rect{xOf(position - lfo), scale.y, xOf(position + lfo) - xOf(position - lfo) + 3, scale.height}, kDim, 6);
      const float envelope = static_cast<float>(EngineRaw(engine, "pos.env")) / 63.0f;
      if (envelope != 0.0f)
      {
        const int from = xOf(position) + 1, to = xOf(position + envelope) + 1;
        g.HLine(std::min(from, to), scale.y + 1, std::abs(to - from) + 1, kDim);
      }
      g.Fill(Rect{xOf(position), scale.y, 3, scale.height}, kInk);
      break;
    }
    case PageGraphic::FxChain:
      DrawFxChain(g, controller, animator, area);
      break;
    case PageGraphic::Keys:
    {
      // The pads' two octaves: scale tones dotted, the root barred, held chords lit.
      const int base = static_cast<int>(synth::kHomePerformanceBaseMidiNote) + std::clamp(state.keyboard.octave, -3, 3) * 12;
      DrawMiniPiano(g, area, controller, animator, base - ((base % 12) + 12) % 12, true);
      break;
    }
    case PageGraphic::Chord:
    {
      // What one key of this track plays: the chord on the root, then the chords of every scale degree.
      const KeyboardSettings& keys = state.keyboard;
      const ChordSettings& shape = state.chords[track];
      const int base = static_cast<int>(synth::kHomePerformanceBaseMidiNote) + std::clamp(keys.octave, -3, 3) * 12;
      const int root = base - ((base % 12) + 12) % 12 + keys.root;
      std::array<std::uint8_t, kMaxPadNotes> notes{};
      const std::size_t count = PadNotes(keys, shape, synth::SynthEngineKind::Juno, root, notes);
      std::array<bool, 128> marked{};
      std::string line = NoteName(root) + " PLAYS ";
      for (std::size_t index = 0; index < count; ++index)
      {
        marked[notes[index]] = true;
        line += (index == 0 ? "" : " ") + NoteName(notes[index]);
      }
      g.TextFit(area.x + 2, area.y + 2, area.width - 4, line, kInk);
      // The scale's own chords (stacked thirds), I to VII.
      KeyboardSettings triads = keys;
      triads.lock = ScaleLock::Off;
      const ChordSettings triadShape{ChordType::Triad, 0};
      std::string degrees;
      for (int semitone = 0, degree = 0; semitone < 12 && degree < 7; ++semitone)
      {
        if (!InScale(keys, root + semitone)) continue;
        ++degree;
        std::array<std::uint8_t, kMaxPadNotes> triad{};
        if (PadNotes(triads, triadShape, synth::SynthEngineKind::Juno, root + semitone, triad) < 3) continue;
        const int third = triad[1] - triad[0];
        const int fifth = triad[2] - triad[0];
        // Uppercase font: minor is "-", as in lead sheets.
        const char* quality = third == 3 && fifth == 6 ? "DIM" : third == 3 ? "-" : fifth == 8 ? "+" : "";
        degrees += std::string(degrees.empty() ? "" : " ") + kNoteNames[static_cast<std::size_t>((root + semitone) % 12)] + quality;
      }
      g.TextFit(area.x + 2, area.y + 12, area.width - 4, "IN KEY  " + degrees, kDim);
      // The pads' two octaves from the root's C: every chord of the octave fits on them.
      DrawMiniPiano(g, Rect{area.x, area.y + 24, area.width, area.height - 24}, controller, animator, root - keys.root, true, &marked);
      break;
    }
    case PageGraphic::Arp:
    {
      // The order this track's arpeggiator plays: the held notes (or the root chord) across the
      // range, as bars by pitch; the step playing now is white.
      const auto seq = host.Sequencer().BuildUiState(track);
      const synth::ArpSettings arp = host.Sequencer().GetArpSettings(track);
      if (arp.latch) g.Text(area.x + area.width - Gfx::Measure("HOLD") - 2, area.y + 1, "HOLD", TrackColor(track));
      std::vector<int> held;
      if (seq.arpActive)
        for (std::size_t index = 0; index < seq.arpNoteCount; ++index) held.push_back(seq.arpNotes[index]);
      if (held.empty())
      {
        const KeyboardSettings& keys = state.keyboard;
        const int base = static_cast<int>(synth::kHomePerformanceBaseMidiNote) + keys.root;
        std::array<std::uint8_t, kMaxPadNotes> notes{};
        const std::size_t count = PadNotes(keys, state.chords[track], synth::SynthEngineKind::Juno, base, notes);
        for (std::size_t index = 0; index < count; ++index) held.push_back(notes[index]);
        if (held.size() < 2) held = {base, base + 4, base + 7};
      }
      std::vector<int> pool;
      for (int octave = 0; octave < std::max<int>(1, arp.octaves); ++octave)
        for (const int note : held) pool.push_back(note + octave * 12);
      std::vector<int> order = pool;
      if (arp.mode != synth::ArpMode::Played) std::sort(order.begin(), order.end());
      if (arp.mode == synth::ArpMode::Down) std::reverse(order.begin(), order.end());
      if (arp.mode == synth::ArpMode::UpDown && order.size() > 2)
        for (std::size_t index = order.size() - 2; index > 0; --index) order.push_back(order[index]);
      if (arp.mode == synth::ArpMode::Random)
        for (std::size_t index = 0; index < order.size(); ++index) std::swap(order[index], order[(index * 7 + 3) % order.size()]);
      const int low = *std::min_element(pool.begin(), pool.end());
      const int high = *std::max_element(pool.begin(), pool.end());
      const Rect lane{area.x + 2, area.y + 10, area.width - 4, area.height - 12};
      const int steps = 16;
      const int width = lane.width / steps;
      const bool off = arp.mode == synth::ArpMode::Off;
      g.Text(area.x + 2, area.y, off ? "ARP OFF" : std::string(synth::kArpModeNames[static_cast<std::size_t>(arp.mode)]) + "  " +
                                       synth::kArpRateNames[std::min<std::size_t>(arp.rate, synth::kArpRateCount - 1)] + "  GATE " + std::to_string(arp.gate) + "%",
             off ? kFaint : kDim);
      for (int step = 0; step < steps; ++step)
      {
        const int note = order[static_cast<std::size_t>(step) % order.size()];
        const int height = 3 + (note - low) * (lane.height - 4) / std::max(1, high - low);
        const int barWidth = std::max(1, (width - 1) * std::max<int>(10, arp.gate) / 100);
        const bool now = seq.arpActive && static_cast<int>(seq.arpTick % static_cast<std::uint32_t>(steps)) == step;
        const Rect bar{lane.x + step * width, lane.y + lane.height - height, barWidth, height};
        if (off) g.Dither(bar, kFaint, 6);
        else g.Fill(bar, now ? kInk : TrackColor(track));
      }
      break;
    }
    case PageGraphic::System:
      DrawSystemInfo(g, controller, animator, area);
      break;
    case PageGraphic::Link:
      DrawLink(g, controller, animator, area);
      break;
    case PageGraphic::Waveform:
    {
      const auto sampler = host.Sampler().BuildUiState(track);
      const Rect graph{area.x + 2, area.y + 10, area.width - 4, area.height - 10};
      std::string title = sampler.hasSample ? sampler.sampleName : std::string("NO SAMPLE - FILE OR REC");
      if (sampler.hasSample && sampler.sampleRate > 0)
      {
        char seconds[16];
        std::snprintf(seconds, sizeof(seconds), "  %.2fS", static_cast<double>(sampler.frameCount) / static_cast<double>(sampler.sampleRate));
        title += seconds;
      }
      g.TextFit(area.x + 2, area.y, area.width - 4, title, sampler.hasSample ? kDim : ((now / 600) % 2 ? kFaint : kDim));
      const float cursor = sampler.frameCount > 0 ? static_cast<float>(sampler.previewCursorFrame) / static_cast<float>(sampler.frameCount) : 0.0f;
      widgets::Waveform(g, graph, sampler.waveform.data(), sampler.hasSample ? sampler.waveform.size() : 0,
                        Glide(animator, track, engine, "sample.start"), Glide(animator, track, engine, "sample.end", 1.0f), cursor, sampler.previewing);
      break;
    }
    case PageGraphic::DrumPads:
      DrawPads(g, controller, animator, area, engine);
      break;
    case PageGraphic::ChopFile:
    case PageGraphic::ChopSlice:
      DrawChopFile(g, controller, animator, page.graphic == PageGraphic::ChopSlice, area, true);
      break;
    case PageGraphic::PlaitsOsc:
      DrawPlaitsOsc(g, controller, animator, area);
      break;
    case PageGraphic::PlaitsGate:
      DrawPlaitsGate(g, controller, animator, area);
      break;
    case PageGraphic::PlaitsMod:
      DrawPlaitsMod(g, controller, animator, area);
      break;
    case PageGraphic::Sing:
    {
      // How a note is sung, as its pitch over time: a first note, the next one played over it (MONO
      // glides to it, POLY starts a voice of its own), then the vibrato coming in after its delay.
      const bool poly = EngineRaw(engine, "voice.mode") != 0;
      const float glide = Glide(animator, track, engine, "voice.glide");
      const float depth = Glide(animator, track, engine, "vib.depth");
      const float rate = Glide(animator, track, engine, "vib.rate", 0.5f);
      const float delay = Glide(animator, track, engine, "vib.delay");
      g.Text(area.x + 2, area.y, poly ? "POLY  NOTES TOGETHER = A CHORD" : "MONO  NOTES TOGETHER = A SLUR", kDim);
      // The track's own word, and the one being sung now when a step's word (or a picked one) sounds.
      // With a lyric the keys played by hand sing it: where they are in it, the word the next one
      // sings, and the track's word, still what a step without one sings.
      if (const synth::VocalSynthEngine* vocal = synth::VocalSynthEngine::From(engine))
      {
        const int singing = host.VocalStatus(track).singing;
        const std::size_t lyric = vocal->LyricLength();
        std::string text = singing >= 0 && singing != vocal->Word() ? "SINGING " + vocal->WordName(singing)
                                                                     : "SINGS " + vocal->WordName(vocal->Word()) + " WHERE A STEP HAS NO WORD";
        if (lyric > 0)
        {
          const std::size_t next = controller.LyricNext();
          const std::string place = "LYRIC " + std::to_string(next + 1) + "/" + std::to_string(lyric);
          text = singing >= 0 ? "SINGING " + vocal->WordName(singing) + "  " + place
                              : place + " NEXT " + vocal->WordName(vocal->LyricWord(next)) + "  STEPS " + vocal->WordName(vocal->Word());
        }
        g.TextFit(area.x + 2, area.y + 9, area.width - 4, text, singing >= 0 ? TrackColor(track) : kDim);
      }
      const Rect graph{area.x + 2, area.y + 20, area.width - 4, area.height - 22};
      const int low = graph.y + graph.height - 6;
      const int high = graph.y + 8;
      const int first = graph.width / 5;  // the first note
      const int slide = poly ? 0 : static_cast<int>(glide * static_cast<float>(graph.width) * 0.22f);
      const int vibrato = first + slide + 6 + static_cast<int>(delay * static_cast<float>(graph.width) * 0.3f);
      // Live in TAB cyan as every graph of a sounding track (the scope, the LFO, the envelopes' play head);
      // the word sung above keeps the track's colour, as the word table's sung pad does.
      const Color line = activity > 0.02f ? kTab : kInk;
      g.DottedHLine(graph.x, low, graph.width, kFaint, 3);
      g.DottedHLine(graph.x, high, graph.width, kFaint, 3);
      g.HLine(graph.x, low, first, line);
      if (poly) g.HLine(graph.x + first, low, graph.width - first, kDim);  // the first voice goes on under the second
      const float phase = activity > 0.02f ? static_cast<float>(now) / 160.0f : 0.0f;
      int previous = poly ? high : low;
      for (int x = first; x < graph.width; ++x)
      {
        float y = static_cast<float>(high);
        if (!poly && x < first + slide) y = static_cast<float>(low) + static_cast<float>(high - low) * static_cast<float>(x - first) / static_cast<float>(std::max(1, slide));
        if (x > vibrato)
        {
          const float fade = std::min(1.0f, static_cast<float>(x - vibrato) / 14.0f);
          y += std::sin(static_cast<float>(x - vibrato) * (0.25f + rate * 0.5f) + phase) * depth * 6.0f * fade;
        }
        const int row = static_cast<int>(std::lround(y));
        g.VLine(graph.x + x, std::min(row, previous), std::abs(row - previous) + 1, line);
        previous = row;
      }
      if (depth > 0.0f) g.DottedVLine(graph.x + vibrato, graph.y, graph.height, kFaint, 2);
      break;
    }
    case PageGraphic::VocalAmp:
    {
      // The level over a note: the attack, the note held, the release after it is let go. The times
      // are drawn by their settings (short ones are most of the range).
      const float level = Glide(animator, track, engine, "amp.level", 0.75f);
      const Rect graph{area.x + 2, area.y + 12, area.width - 4, area.height - 14};
      g.Text(area.x + 2, area.y, "NOTE ON", kDim);
      g.Text(area.x + area.width - 2 - Gfx::Measure("LET GO"), area.y, "LET GO", kDim);
      widgets::Envelope(g, graph,
                        {{0.03f + 0.6f * Glide(animator, track, engine, "env.attack"), 0.02f, 0.02f, 0.5f,
                          0.03f + 0.6f * Glide(animator, track, engine, "env.release")}},
                        {{level, level, level, level, 0.0f}}, kInk);
      if (activity > 0.02f)
      {
        const float position = std::fmod(static_cast<float>(now) / 900.0f, 1.0f);
        g.VLine(graph.x + static_cast<int>(position * static_cast<float>(graph.width)), graph.y, graph.height, kTab);
      }
      break;
    }
    case PageGraphic::Lyric:
      DrawLyric(g, controller, area);
      break;
    case PageGraphic::None:
    default:
      break;
  }
}

// A page of slots (INSTR pages and SETUP): parameter cells with value bars, action cells, the
// gliding focus frame and the page graphic. `current` animates edits and presses.
void DrawSlotPage(Gfx& g, const Controller& controller, Animator& animator, const InstrumentPage& page, std::uint8_t focus, bool current,
                  std::uint32_t focusKey)
{
  const UiState& state = controller.State();
  const std::uint32_t now = animator.Now();
  for (std::size_t slotIndex = 0; slotIndex < kGridCount; ++slotIndex)
  {
    const Slot& slot = page.slots[slotIndex];
    const Rect cell = Cell(slotIndex / kGridColumns, slotIndex % kGridColumns);
    if (slot.IsAction())
    {
      widgets::ActionCell(g, cell, slot.label, current && state.gridDown[slotIndex], kDim);
      if (current) GridRipple(g, animator, slotIndex, kInk);
      continue;
    }
    if (!slot.IsParameter()) continue;
    synth::SynthParameterInfo info;
    std::string text;
    if (!controller.SlotValue(slot, info, text))
    {
      widgets::ParamCell(g, cell, slot.label, "--", -1.0f, CellStyle::Disabled);
      continue;
    }
    float fraction = ParamFraction(info);
    if (fraction >= 0.0f)
      fraction = animator.Smooth(Animator::Key(slot.id, static_cast<std::uint32_t>(state.track) * 31u + 7u), fraction, 60.0f);
    const float flash = current ? fx::Decay(now, animator.ValueChangedAt(slotIndex), 320) : 0.0f;
    widgets::ParamCell(g, cell, slot.label, text, fraction, slotIndex == focus ? CellStyle::Focused : CellStyle::Normal, flash, now, false);
    if (current) GridRipple(g, animator, slotIndex, kInk);
  }
  // The focus frame glides from cell to cell instead of jumping.
  if (page.slots[focus].IsParameter())
  {
    const Rect target = Cell(focus / kGridColumns, focus % kGridColumns);
    const int x = static_cast<int>(std::lround(animator.Smooth(focusKey, static_cast<float>(target.x), 50.0f)));
    const int y = static_cast<int>(std::lround(animator.Smooth(focusKey + 1, static_cast<float>(target.y), 50.0f)));
    fx::MarchingAnts(g, Rect{x - 1, y - 1, target.width + 2, target.height + 2}, kInk, now);
  }
  if (page.graphic != PageGraphic::None) DrawGraphic(g, controller, animator, page);
  for (std::size_t slotIndex = 0; slotIndex < kGridCount; ++slotIndex)
  {
    if (!page.slots[slotIndex].Empty() || InArea(page.area, slotIndex)) continue;
    const Rect cell = Cell(slotIndex / kGridColumns, slotIndex % kGridColumns);
    g.Pixel(cell.x + cell.width / 2, cell.y + cell.height / 2, kShade);
  }
}

// The word table of a vocal track over the whole content (Controller::WordPickerActive): SING's WORD
// cell held, or steps selected on the WORD lane. The pads are the singer's pronunciations, laid out as
// they lie (four rows of eight), a page at a time; the title says what gets the word.
void DrawWordPicker(Gfx& g, const Controller& controller)
{
  const UiState& state = controller.State();
  const synth::VocalSynthEngine* vocal = controller.ActiveVocal();
  if (vocal == nullptr) return;
  const int current = controller.WordPickCurrent();
  const std::size_t page = controller.WordPickPage();
  const std::size_t pages = controller.WordPickPageCount();
  // What is being given a word: the selected steps, or the track (SING's WORD cell). A long word is cut
  // short of the page count, and the hint goes when there is no room left for it.
  const std::string count = pages > 1 ? std::to_string(page + 1) + "/" + std::to_string(pages) : std::string();
  const int right = count.empty() ? kContentRight : kContentRight - Gfx::Measure(count) - 6;
  int x = kContentX;
  if (controller.StepWordPickerActive())
  {
    const auto seq = controller.HostView().Sequencer().BuildUiState(state.track);
    const std::string steps = seq.heldStepCount > 1 ? std::to_string(seq.heldStepCount) + " STEPS" : "STEP " + std::to_string(seq.primaryHeldStep + 1);
    x = g.Text(x, kContentY, steps, kCtrl);
    x = g.TextFit(x + 6, kContentY, right - x - 6, current < 0 ? "TRACK'S " + vocal->WordName(vocal->Word()) : vocal->WordName(current),
                  current < 0 ? kDim : kInk);
  }
  else
  {
    x = g.Text(x, kContentY, "WORD", kCtrl);
    x = g.TextFit(x + 6, kContentY, right - x - 6, vocal->WordName(current), kInk);
  }
  if (x + 8 + Gfx::Measure("PADS PICK") <= right) g.Text(x + 8, kContentY, "PADS PICK", kFaint);
  if (!count.empty()) g.Text(kContentRight - Gfx::Measure(count), kContentY, count, kFn);
  g.DottedHLine(kContentX, kContentY + 10, kContentWidth, kFaint);
  const int top = kContentY + 14;
  DrawWordTable(g, controller, Rect{kContentX, top, kContentWidth, kContentY + kContentHeight - top});
}

void InstrumentScene(Gfx& g, const Controller& controller, Animator& animator, std::uint8_t pageIndex)
{
  const InstrumentPageList list = controller.InstrumentPages();
  const std::size_t index = std::min<std::size_t>(pageIndex, list.count - 1);
  const UiState& state = controller.State();
  if (index == controller.CurrentPage() && controller.WordCellPickerActive())
  {
    DrawWordPicker(g, controller);
    return;
  }
  const std::uint8_t focus = state.instrumentFocus[std::min<std::size_t>(index, state.instrumentFocus.size() - 1)];
  DrawSlotPage(g, controller, animator, list.pages[index], focus, index == controller.CurrentPage(),
               Animator::Key("instr-focus", static_cast<std::uint32_t>(state.track) * 16u + static_cast<std::uint32_t>(index)));
}

// SEQ ROLL: the pattern as a piano roll. Steps run left to right (the GRID's 16 keys, row by row),
// pitch bottom to top; each note is a bar as long as it plays, its fill as strong as its velocity.
// The strip at the bottom is the GRID: lit where a step holds notes, white where it is selected.
void DrawPianoRoll(Gfx& g, const Controller& controller, Animator& animator, const synth::SequencerUiState& seq)
{
  const UiState& state = controller.State();
  const std::uint32_t now = animator.Now();
  const auto& sequencer = controller.HostView().Sequencer();
  // The roll shows the GRID's page of the pattern.
  const std::size_t length = std::max<std::size_t>(1, seq.tracks[state.track].stepCount);
  const std::size_t first = seq.firstViewStep;
  const std::size_t steps = std::clamp<std::size_t>(length > first ? length - first : 1, 1, kGridCount);
  const Color trackColor = TrackColor(state.track);
  constexpr int kGutter = 20;
  constexpr int kStrip = 9;
  const int x0 = kContentX + kGutter;
  // The page's steps share the width, so a pattern shorter than the GRID fills it too (with a column
  // a sixteenth wide, an 8-step pattern took the left half). The strip under it follows the columns.
  const int column = (kContentWidth - kGutter) / static_cast<int>(steps);
  const int top = kContentY + 1;
  const int bottom = kContentBottom - kStrip - 2;

  // Every note of the page, to fit the pitch range around them: only the steps the pattern has (notes
  // left past its end after it was shortened are not drawn, so they widen nothing).
  std::array<std::array<synth::SynthSequencer::StepNoteView, 8>, kGridCount> notes{};
  std::array<std::size_t, kGridCount> counts{};
  int low = 128, high = -1;
  for (std::size_t step = 0; step < steps; ++step)
  {
    counts[step] = sequencer.StepNoteEvents(state.track, first + step, notes[step]);
    for (std::size_t index = 0; index < counts[step]; ++index)
    {
      low = std::min<int>(low, notes[step][index].note);
      high = std::max<int>(high, notes[step][index].note);
    }
  }
  // Notes of the page before that still sound on this one.
  std::array<std::array<synth::SynthSequencer::StepNoteView, 8>, kGridCount> carried{};
  std::array<std::size_t, kGridCount> carriedCounts{};
  if (first >= kGridCount)
  {
    for (std::size_t step = 0; step < kGridCount; ++step)
    {
      const std::size_t pulseStart = (first - kGridCount + step) * synth::kSequencerPulsesPerStep;
      std::array<synth::SynthSequencer::StepNoteView, 8> before{};
      const std::size_t count = sequencer.StepNoteEvents(state.track, first - kGridCount + step, before);
      for (std::size_t index = 0; index < count; ++index)
      {
        const std::size_t end = pulseStart + before[index].microstep * synth::kSequencerPulsesPerMicrostep +
                                synth::SequencerNoteSoundingPulses(before[index].hits, before[index].lengthPulses);
        if (end <= first * synth::kSequencerPulsesPerStep) continue;
        carried[step][carriedCounts[step]++] = before[index];
        low = std::min<int>(low, before[index].note);
        high = std::max<int>(high, before[index].note);
      }
    }
  }
  // The notes the pads hold (chord tones too): their rows light up, the rows a tapped step writes.
  // How hard: a drum's row lights as dense as its pad hits, a note's as a checker.
  const bool drums = controller.DrumTrack();
  // A chop's roll is a row per slice in play, slice 1 on top, as its STEP view.
  const bool chop = controller.ChopTrack();
  std::array<std::uint8_t, 128> pressed{};
  int pressedLow = 128, pressedHigh = -1;
  for (std::size_t pad = 0; pad < state.padNote.size(); ++pad)
  {
    if (state.padNote[pad] == kNoNote || state.padTrack[pad] != state.track) continue;
    const std::uint8_t velocity = std::max<std::uint8_t>(state.padVelocity[pad], 1);
    const auto press = [&](std::uint8_t note) {
      pressed[note & 0x7F] = std::max(pressed[note & 0x7F], velocity);
      pressedLow = std::min<int>(pressedLow, note & 0x7F);
      pressedHigh = std::max<int>(pressedHigh, note & 0x7F);
    };
    press(state.padNote[pad]);
    for (std::size_t voice = 0; voice < state.padChordCount[pad]; ++voice) press(state.padChord[pad][voice]);
  }
  // A melodic track's roll keeps every key the pads play at this octave, used or not (nothing folds
  // away), widened for notes of the page and held notes outside it. A drum track's fits its hits.
  int padLow = 128, padHigh = -1;
  if (!drums && !chop)
    for (std::size_t row = 0; row < kRows; ++row)
      for (std::size_t column = kPadFirstColumn; column < kPadFirstColumn + kPadColumns; ++column)
      {
        int note = 0;
        if (!controller.PadNoteFor(row, column, note)) continue;
        padLow = std::min(padLow, note);
        padHigh = std::max(padHigh, note);
      }
  if (padHigh >= 0)
  {
    low = std::min(high < 0 ? padLow : low, padLow);
    high = std::max(high, padHigh);
  }
  else if (high < 0)
  {
    low = static_cast<int>(synth::kHomePerformanceBaseMidiNote) + std::clamp(state.keyboard.octave, -3, 3) * 12;
    high = low + 12;
  }
  else
  {
    low -= 2;
    high += 2;
    while (high - low < 12)
    {
      --low;
      ++high;
    }
  }
  // A held note outside the range widens it, so its row is on screen.
  if (pressedHigh >= 0)
  {
    low = std::min(low, pressedLow - (padHigh >= 0 ? 0 : 1));
    high = std::max(high, pressedHigh + (padHigh >= 0 ? 0 : 1));
  }
  // At most 41 rows of 2 pixels: too wide a range keeps the 41 around the pads' (or the notes') middle.
  if (high - low > 40)
  {
    const int middle = padHigh >= 0 ? (padLow + padHigh) / 2 : (low + high) / 2;
    low = std::clamp(middle - 20, low, high - 40);
    high = low + 40;
  }
  low = std::max(0, low);
  high = std::min(127, high);
  if (chop)
  {
    low = synth::ChopSliceNote(0);
    high = synth::ChopSliceNote(controller.ChopSliceCount() - 1);
  }
  const int rows = high - low + 1;
  const int rowHeight = std::max(2, (bottom - top) / rows);
  const int height = rowHeight * rows;
  const int y0 = top + (bottom - top - height) / 2;
  auto rowY = [&](int note) { return y0 + (chop ? note - low : high - note) * rowHeight; };

  // A chop's rows: numbered (every fourth when they are thin), in fours as its pads are.
  for (int note = low; chop && note <= high; ++note)
  {
    const int row = note - low;
    const int y = rowY(note);
    if (row % 4 == 0 && row > 0) g.DottedHLine(x0, y, column * static_cast<int>(steps), kShade, 2);
    // Every fourth on thin rows, unless a held one beside it (its label is taller than a row) takes the place.
    const bool besideHeld = (note > low && pressed[static_cast<std::size_t>(note - 1)] != 0) || (note < high && pressed[static_cast<std::size_t>(note + 1)] != 0);
    if (rowHeight >= 8 || (row % 4 == 0 && !besideHeld)) g.Text(kContentX, std::max(top, y + (rowHeight - 7) / 2), SliceName(note), kFaint, Font::Micro);
  }
  // Keyboard rows: black keys shaded, every C labelled.
  for (int note = low; !chop && note <= high; ++note)
  {
    const int pitch = note % 12;
    const bool black = pitch == 1 || pitch == 3 || pitch == 6 || pitch == 8 || pitch == 10;
    const int y = rowY(note);
    if (black) g.Dither(Rect{x0, y, column * static_cast<int>(steps), rowHeight}, kShade, 3);
    if (pitch == 0)
    {
      g.DottedHLine(x0, y + rowHeight - 1, column * static_cast<int>(steps), kShade, 2);
      if (rowHeight >= 3 || note % 24 == 0) g.Text(kContentX, std::max(top, y + rowHeight - 7), NoteName(note), kFaint, Font::Micro);
    }
  }
  // Held notes: their rows lit across the page (a checker; a drum as dense as its pad hits), their
  // names (a drum's) inverse in the gutter.
  for (int note = low; note <= high; ++note)
  {
    const std::uint8_t held = pressed[static_cast<std::size_t>(note)];
    if (held == 0) continue;
    const int y = rowY(note);
    g.Dither(Rect{x0, y, column * static_cast<int>(steps), rowHeight}, kInk, drums || chop ? DrumDensity(held) : 8);
    const int labelY = std::clamp(y + rowHeight / 2 - 4, top, bottom - 8);
    const std::string_view drum = drums ? DrumName(note) : std::string_view{};
    g.Fill(Rect{kContentX, labelY, kGutter - 2, 8}, kInk);
    g.Text(kContentX + 1, labelY + 1, chop ? SliceName(note) : drum.empty() ? NoteName(note) : std::string(drum), kBlack, Font::Micro);
  }
  // Beats, the selection and the playhead.
  for (std::size_t step = 0; step <= steps; step += 4)
    for (int y = y0; y < y0 + height; y += 2) g.Pixel(x0 + static_cast<int>(step) * column, y, step % 16 == 0 ? kDim : kShade);
  for (std::size_t step = 0; step < steps; ++step)
    if (seq.steps[step].held) g.Dither(Rect{x0 + static_cast<int>(step) * column, y0, column, height}, kInk, 3);
  // The notes. A note with HITS is cut into them (ForEachHit), in the same style as a whole bar: on a
  // lit row or selected step solid and cut out of the light, else as dense as it is loud, each hit
  // starting with a solid column.
  const int rollRight = x0 + column * static_cast<int>(steps);
  const auto drawHits = [&](int startPulse, const synth::SynthSequencer::StepNoteView& note, bool strong) {
    const int y = rowY(note.note);
    const int height = std::max(1, rowHeight - 1);
    if (strong)
    {
      int spanLeft = rollRight, spanRight = x0;
      ForEachHit(x0, rollRight, column, startPulse, note.lengthPulses, note.hits, y, height, [&](const Rect& piece, bool) {
        spanLeft = std::min(spanLeft, piece.x);
        spanRight = std::max(spanRight, piece.x + piece.width);
      });
      if (spanRight > spanLeft) g.Fill(Rect{spanLeft, y - 1, spanRight - spanLeft, height + 2}, kBlack);
    }
    ForEachHit(x0, rollRight, column, startPulse, note.lengthPulses, note.hits, y, height, [&](const Rect& piece, bool attack) {
      if (strong) g.Fill(piece, trackColor);
      else g.Dither(piece, trackColor, 6 + note.velocity * 10 / 127);
      if (attack) g.Fill(Rect{piece.x, piece.y, 1, piece.height}, trackColor);
    });
  };
  for (std::size_t step = 0; step < kGridCount; ++step)
  {
    const std::size_t pulseStart = step * synth::kSequencerPulsesPerStep;
    for (std::size_t index = 0; index < carriedCounts[step]; ++index)
    {
      const auto& note = carried[step][index];
      if (note.note < low || note.note > high) continue;
      const int start = static_cast<int>(pulseStart + note.microstep * synth::kSequencerPulsesPerMicrostep) - static_cast<int>(kGridCount * synth::kSequencerPulsesPerStep);
      if (note.hits > 1)
      {
        drawHits(start, note, pressed[note.note & 0x7F] != 0);
        continue;
      }
      const int inPage = start + static_cast<int>(note.lengthPulses);
      const Rect bar{x0, rowY(note.note), std::min(inPage * column / static_cast<int>(synth::kSequencerPulsesPerStep), column * static_cast<int>(steps)), std::max(1, rowHeight - 1)};
      // On a lit row the bar is cut out of the light, solid in the track's color.
      if (pressed[note.note & 0x7F] != 0)
      {
        g.Fill(Rect{bar.x, bar.y - 1, bar.width, bar.height + 2}, kBlack);
        g.Fill(bar, trackColor);
        continue;
      }
      g.Dither(bar, trackColor, 6 + note.velocity * 10 / 127);
    }
  }
  for (std::size_t step = 0; step < steps; ++step)
  {
    for (std::size_t index = 0; index < counts[step]; ++index)
    {
      const auto& note = notes[step][index];
      if (note.note < low || note.note > high) continue;
      if (note.hits > 1)
      {
        drawHits(static_cast<int>(step * synth::kSequencerPulsesPerStep + note.microstep * synth::kSequencerPulsesPerMicrostep), note,
                 pressed[note.note & 0x7F] != 0 || seq.steps[step].held);
        continue;
      }
      const int x = x0 + static_cast<int>(step) * column + static_cast<int>(note.microstep) * column / synth::kSequencerMicrostepCount;
      const int width = std::max(2, static_cast<int>(note.lengthPulses) * column / synth::kSequencerPulsesPerStep - 1);
      const Rect bar{x, rowY(note.note), std::min(width, x0 + column * static_cast<int>(steps) - x), std::max(1, rowHeight - 1)};
      // Notes keep the track's color everywhere: a selected step's (its column is lit) and a lit
      // row's are solid, cut out of the light; the others as dense as they are loud.
      const bool held = seq.steps[step].held;
      if (pressed[note.note & 0x7F] != 0 || held)
      {
        g.Fill(Rect{bar.x, bar.y - 1, bar.width, bar.height + 2}, kBlack);
        g.Fill(bar, trackColor);
        continue;
      }
      g.Dither(bar, trackColor, 6 + note.velocity * 10 / 127);
      g.Fill(Rect{bar.x, bar.y, 1, bar.height}, trackColor);
    }
  }
  if (seq.playing)
  {
    const float head = seq.patternProgress * static_cast<float>(length) - static_cast<float>(first);
    if (head >= 0.0f && head < static_cast<float>(steps)) g.VLine(x0 + static_cast<int>(head * static_cast<float>(column)), y0, height, kPlay);
  }
  // The GRID strip.
  const int stripY = kContentBottom - kStrip;
  for (std::size_t step = 0; step < kGridCount; ++step)
  {
    const Rect cell{x0 + static_cast<int>(step) * column + 1, stripY, column - 2, kStrip - 2};
    if (step >= steps) continue;
    const auto& info = seq.steps[step];
    if (info.held) g.Fill(cell, kInk);
    else if (info.playing && seq.playing) g.Fill(cell, kPlay);
    else if (info.hasEvents) g.Dither(cell, trackColor, 10);
    else g.Stroke(cell, kShade);
    if (step % 4 == 0) g.Text(cell.x, stripY - 8, std::to_string(first + step + 1), kFaint, Font::Micro);
  }
  // A vocal track: the word each step sings, along the top of its column, running on over the steps
  // after it that have none (as much of its name as that holds).
  if (controller.ActiveVocal() != nullptr)
    for (std::size_t step = 0; step < steps; ++step)
    {
      const std::string word = StepWordName(controller, seq.steps[step].word);
      if (word.empty()) continue;
      const int x = x0 + static_cast<int>(step) * column;
      int room = column - 1;
      for (std::size_t next = step + 1; next < steps && seq.steps[next].word < 0 && room < Gfx::Measure(word); ++next) room += column;
      std::size_t fits = word.size();
      while (fits > 1 && Gfx::Measure(std::string_view(word).substr(0, fits)) > room) --fits;
      const std::string_view shown = std::string_view(word).substr(0, fits);
      const int width = std::min(room, Gfx::Measure(shown) + 1);
      g.Fill(Rect{x + 1, top, width, 8}, seq.steps[step].held ? kInk : kBlack);
      g.Text(x + 1, top, shown, seq.steps[step].held ? kBlack : trackColor, Font::Micro);
    }
  // An empty pattern says how to fill it, unless a held note's row is to be seen.
  if (seq.populatedStepCount == 0 && pressedHigh < 0)
  {
    const Rect band{x0, y0 + height / 2 - 10, column * static_cast<int>(steps), 20};
    g.Fill(band, kBlack);
    g.TextAligned(Rect{band.x, band.y, band.width, 10}, "HOLD A PAD + TAP STEPS", kDim, Font::Micro, Align::Center);
    g.TextAligned(Rect{band.x, band.y + 10, band.width, 10}, "TAP STEP + PADS  HOLD OK TAKES", (now / 600) % 2 ? kFaint : kShade, Font::Micro, Align::Center);
  }
}

// The STEP view of the note page, the drum machine's look for every track. Left, a row per drum (a drum
// track's kit) or per pitch (a melodic track: every key the pads play at this octave, used or not, as
// in the piano roll, nothing folded away) over the steps of the page, the whole beat at a glance;
// right, the GRID as it lies under the fingers, for the drum or note the pads chose. A row whose pad
// is down is lit across (a drum's as dense as the pad hits), the row a tapped step writes into; notes
// keep the track's color everywhere.
void DrawStepMachine(Gfx& g, const Controller& controller, Animator& animator, const synth::SequencerUiState& seq)
{
  const UiState& state = controller.State();
  const std::uint32_t now = animator.Now();
  const auto& sequencer = controller.HostView().Sequencer();
  const std::size_t length = seq.tracks[state.track].stepCount;
  const std::size_t first = seq.firstViewStep;
  const Color trackColor = TrackColor(state.track);
  const bool drums = controller.DrumTrack();
  // A chop has a row per slice in play, slice 1 on top, as the kit has a row per drum.
  const bool chop = controller.ChopTrack();
  const bool lanes = drums || chop;
  const int laneCount = drums ? static_cast<int>(kDrumNotes.size()) : chop ? static_cast<int>(controller.ChopSliceCount()) : 0;
  const auto laneNote = [&](int lane) {
    return drums ? static_cast<int>(kDrumNotes[static_cast<std::size_t>(lane)]) : synth::ChopSliceNote(static_cast<std::size_t>(lane));
  };
  const bool playingHere = seq.playing && seq.currentStep >= first && seq.currentStep < first + kGridCount;

  // How hard each note is held on the pads (0: not held), chord tones too.
  std::array<std::uint8_t, 128> heldVelocity{};
  for (std::size_t pad = 0; pad < state.padNote.size(); ++pad)
  {
    if (state.padNote[pad] == kNoNote || state.padTrack[pad] != state.track) continue;
    const std::uint8_t velocity = std::max<std::uint8_t>(state.padVelocity[pad], 1);
    const auto hold = [&](std::uint8_t note) { heldVelocity[note & 0x7F] = std::max(heldVelocity[note & 0x7F], velocity); };
    hold(state.padNote[pad]);
    for (std::size_t voice = 0; voice < state.padChordCount[pad]; ++voice) hold(state.padChord[pad][voice]);
  }
  std::array<std::array<synth::SynthSequencer::StepNoteView, 8>, kGridCount> notes{};
  std::array<std::size_t, kGridCount> counts{};
  // The steps the pattern has: notes left past its end (it was shortened) are neither drawn nor fitted.
  for (std::size_t step = 0; step < kGridCount && first + step < length; ++step) counts[step] = sequencer.StepNoteEvents(state.track, first + step, notes[step]);
  // The drum or note the GRID shows: the one the pads chose last.
  const int picked = drums ? kDrumNotes[controller.DrumLane()]
                     : chop  ? synth::ChopSliceNote(controller.ChopSlice())
                             : (state.noteLane[state.track] == kNoNote ? -1 : state.noteLane[state.track]);

  // The rows. A melodic track's: from the highest pitch down, the pads' range at this octave widened
  // for notes of the page, held and chosen notes outside it; at most 41 rows, around the pads' middle.
  int low = 0, high = 0;
  int rows = laneCount;
  if (!lanes)
  {
    int padLow = 128, padHigh = -1;
    for (std::size_t row = 0; row < kRows; ++row)
      for (std::size_t column = kPadFirstColumn; column < kPadFirstColumn + kPadColumns; ++column)
      {
        int note = 0;
        if (!controller.PadNoteFor(row, column, note)) continue;
        padLow = std::min(padLow, note);
        padHigh = std::max(padHigh, note);
      }
    low = padHigh >= 0 ? padLow : 128;
    high = padHigh;
    const auto widen = [&](int note) {
      low = std::min(low, note);
      high = std::max(high, note);
    };
    for (std::size_t step = 0; step < kGridCount; ++step)
      for (std::size_t slot = 0; slot < counts[step]; ++slot) widen(notes[step][slot].note);
    for (int note = 0; note < 128; ++note)
      if (heldVelocity[static_cast<std::size_t>(note)] != 0) widen(note);
    if (picked >= 0) widen(picked);
    if (high < 0)
    {
      low = static_cast<int>(synth::kHomePerformanceBaseMidiNote) + std::clamp(state.keyboard.octave, -3, 3) * 12;
      high = low + 12;
    }
    if (high - low > 40)
    {
      const int middle = padHigh >= 0 ? (padLow + padHigh) / 2 : (low + high) / 2;
      low = std::clamp(middle - 20, low, high - 40);
      high = low + 40;
    }
    rows = high - low + 1;
  }
  const auto rowOf = [&](int note) {
    if (!lanes) return note < low || note > high ? -1 : high - note;
    for (int lane = 0; lane < laneCount; ++lane)
      if (laneNote(lane) == note) return lane;
    return -1;
  };
  const auto noteOf = [&](int row) { return lanes ? laneNote(row) : high - row; };
  const int chosen = picked >= 0 ? rowOf(picked) : -1;

  const int label = lanes ? 14 : 20;
  constexpr int kColumn = 5;
  constexpr int kMatrixWidth = kColumn * static_cast<int>(kGridCount);
  const int rowHeight = lanes ? kContentHeight / laneCount : std::max(2, kContentHeight / rows);
  // Rows tall enough for a drum's marks (and the stack of a roll's hits): the kit's eight, a chop's eight.
  const bool tall = lanes && rowHeight >= 9;
  const int matrixHeight = rowHeight * rows;
  const int x0 = kContentX + label;
  const int top = kContentY + (kContentHeight - matrixHeight) / 2;
  const int steps = static_cast<int>(std::min<std::size_t>(kGridCount, length > first ? length - first : 0));

  // Row backgrounds: black keys shaded (melodic), the chosen row, the rows whose pads are down.
  for (int row = 0; row < rows; ++row)
  {
    const int y = top + row * rowHeight;
    const int note = noteOf(row);
    const std::uint8_t held = heldVelocity[static_cast<std::size_t>(note)];
    const int pitch = note % 12;
    if (!lanes && (pitch == 1 || pitch == 3 || pitch == 6 || pitch == 8 || pitch == 10)) g.Dither(Rect{x0, y, kMatrixWidth, rowHeight}, kShade, 3);
    // Lit across: a drum (a slice) as dense as its pad hits (the four pad rows), a note a checker.
    if (held != 0) g.Dither(Rect{x0, y, kMatrixWidth, rowHeight - (lanes ? 1 : 0)}, kInk, lanes ? DrumDensity(held) : 8);
    else if (row == chosen) g.Dither(Rect{x0, y, kMatrixWidth, rowHeight - (lanes ? 1 : 0)}, kShade, 8);
    if (!lanes && pitch == 0) g.DottedHLine(x0, y + rowHeight - 1, kMatrixWidth, kShade, 2);
    // A chop's rows in fours, as its pads are.
    if (chop && row % 4 == 0 && row > 0) g.DottedHLine(x0, y, kMatrixWidth, kFaint, 2);
  }
  // Beats (melodic: the rows are too thin for the dots of the drum rows), the selected steps' columns.
  if (!lanes)
    for (int step = 0; step <= steps; step += 4)
      for (int y = top; y < top + matrixHeight; y += 2) g.Pixel(x0 + step * kColumn, y, step % 16 == 0 ? kDim : kShade);
  for (int step = 0; step < steps; ++step)
    if (seq.steps[static_cast<std::size_t>(step)].held) g.Dither(Rect{x0 + step * kColumn, top, kColumn, matrixHeight}, kInk, 3);
  // Names: every drum; a melodic track's C rows, and the chosen and held notes inverse.
  const auto litRow = [&](int row) {
    return row >= 0 && row < rows && (row == chosen || heldVelocity[static_cast<std::size_t>(noteOf(row)) & 0x7F] != 0);
  };
  for (int row = 0; row < rows; ++row)
  {
    const int y = top + row * rowHeight;
    const int note = noteOf(row);
    const bool lit = row == chosen || heldVelocity[static_cast<std::size_t>(note)] != 0;
    if (drums)
    {
      if (lit) g.Fill(Rect{kContentX, y, label - 2, rowHeight - 1}, kInk);
      g.Text(kContentX + 1, y + (rowHeight - 6) / 2, kDrumNames[static_cast<std::size_t>(row)], lit ? kBlack : kDim, Font::Micro);
      for (int step = 0; step < steps; ++step)
      {
        bool hit = false;
        for (std::size_t slot = 0; slot < counts[static_cast<std::size_t>(step)]; ++slot) hit = hit || notes[static_cast<std::size_t>(step)][slot].note == note;
        if (!hit && heldVelocity[static_cast<std::size_t>(note)] == 0) g.Pixel(x0 + step * kColumn + 2, y + rowHeight / 2, step % 4 == 0 ? kFaint : kShade);
      }
      continue;
    }
    if (chop)
    {
      // Numbers: every slice in rows of eight, every fourth in sixteen (and the lit ones); a dot on
      // each empty step of the tall rows, as the kit's.
      const std::string number = std::to_string(row + 1);
      if (tall)
      {
        if (lit) g.Fill(Rect{kContentX, y, label - 2, rowHeight - 1}, kInk);
        g.Text(kContentX + 1, y + (rowHeight - 6) / 2, number, lit ? kBlack : kDim, Font::Micro);
      }
      else if (lit || (row % 4 == 0 && !litRow(row - 1) && !litRow(row + 1)))
      {
        // Every fourth, unless a lit one beside it takes the place (its label is taller than a row).
        const int labelY = std::clamp(y + rowHeight / 2 - 4, kContentY, kContentBottom - 8);
        if (lit) g.Fill(Rect{kContentX, labelY, label - 2, 8}, kInk);
        g.Text(kContentX + 1, labelY + 1, number, lit ? kBlack : kDim, Font::Micro);
      }
      for (int step = 0; step < steps; ++step)
      {
        bool hit = false;
        for (std::size_t slot = 0; slot < counts[static_cast<std::size_t>(step)]; ++slot) hit = hit || notes[static_cast<std::size_t>(step)][slot].note == note;
        if (!hit && heldVelocity[static_cast<std::size_t>(note)] == 0) g.Pixel(x0 + step * kColumn + 2, y + rowHeight / 2, step % 4 == 0 ? kFaint : kShade);
      }
      continue;
    }
    if (!lit && note % 12 != 0) continue;
    const int labelY = std::clamp(y + rowHeight / 2 - 4, kContentY, kContentBottom - 8);
    if (lit) g.Fill(Rect{kContentX, labelY, label - 2, 8}, kInk);
    if (lit || rowHeight >= 3 || note % 24 == 0) g.Text(kContentX + 1, labelY + 1, NoteName(note), lit ? kBlack : kFaint, Font::Micro);
  }
  // The hits, in the track's color: on a lit or chosen row cut out of its light and stronger.
  for (int step = 0; step < steps; ++step)
  {
    const bool head = playingHere && seq.currentStep == first + static_cast<std::size_t>(step);
    for (std::size_t slot = 0; slot < counts[static_cast<std::size_t>(step)]; ++slot)
    {
      const auto& note = notes[static_cast<std::size_t>(step)][slot];
      const int row = rowOf(note.note);
      if (row < 0) continue;
      const int y = top + row * rowHeight;
      const int late = note.microstep;
      const int x = x0 + step * kColumn + late * (kColumn - 3) / (synth::kSequencerMicrostepCount - 1);
      // On the beat it fills the step; off it, a sliver where in the step it falls.
      const Rect mark = tall ? Rect{x, y + 2, late == 0 ? kColumn - 1 : 2, rowHeight - 5}
                             : Rect{x, y, late == 0 ? kColumn - 1 : 2, std::max(1, rowHeight - 1)};
      const std::uint8_t held = heldVelocity[note.note & 0x7F];
      const bool strong = held != 0 || row == chosen || seq.steps[static_cast<std::size_t>(step)].held;
      if (strong) g.Fill(Rect{mark.x - 1, mark.y - (tall ? 1 : 0), mark.width + 2, mark.height + (tall ? 2 : 0)}, kBlack);
      const int density = head ? 16 : lanes ? (held != 0 ? std::max(8, DrumDensity(note.velocity)) : DrumDensity(note.velocity))
                                            : (strong ? 16 : 6 + note.velocity * 10 / 127);
      const Color ink = head ? kPlay : trackColor;
      if (note.hits > 1 && tall)
      {
        // HITS in a drum's 4-pixel mark: no room to cut it in time, so its hits are stacked, a stroke
        // each (the tremolo strokes of a roll), black between them: as many strokes as hits.
        g.Fill(mark, kBlack);
        for (int hit = 0; hit < note.hits; ++hit)
        {
          const int from = mark.y + hit * (mark.height + 1) / note.hits;
          const int to = mark.y + (hit + 1) * (mark.height + 1) / note.hits - 1;
          g.Fill(Rect{mark.x, from, mark.width, 1}, ink);
          if (to - from > 1) g.Dither(Rect{mark.x, from + 1, mark.width, to - from - 1}, ink, density);
        }
        continue;
      }
      // A melodic row is too thin for the stack: the mark is cut once, a note that repeats (a sliver off
      // the beat one pixel wider for it, still inside its step); how many, the GRID beside shows.
      const Rect shown = note.hits > 1 && mark.width < 3 ? Rect{mark.x, mark.y, 3, mark.height} : mark;
      g.Dither(shown, ink, density);
      if (note.hits > 1) g.Fill(Rect{shown.x + shown.width / 2, shown.y, 1, shown.height}, kBlack);
    }
  }
  if (playingHere)
    for (int y = top; y < top + matrixHeight; y += 2)
      g.Pixel(x0 + static_cast<int>(seq.currentStep - first) * kColumn + 2, y, kPlay);
  // No words over an empty pattern here: the matrix is too narrow for them and they covered the names
  // (the piano roll, which has the width, keeps its hint).

  // The GRID: the same 4 x 4 as the keys, for the chosen drum or note.
  constexpr int kGap = 2;
  const int left = x0 + kMatrixWidth + 6;
  const int cellWidth = (kContentRight - left - 3 * kGap) / 4;
  const int nameHeight = 11;
  const int gridTop = kContentY + nameHeight;
  const int cellHeight = (kContentBottom - gridTop - 3 * kGap) / 4;
  const std::string chosenName = picked < 0 ? std::string("PADS: A NOTE")
                                 : drums    ? std::string(kDrumNames[controller.DrumLane()])
                                 : chop     ? "SLICE " + SliceName(picked)
                                            : NoteName(picked);
  g.TextFit(left, kContentY + 1, kContentRight - left, chosenName, picked < 0 ? kFaint : kInk, picked < 0 ? Font::Micro : Font::Small);
  for (std::size_t index = 0; index < kGridCount; ++index)
  {
    const Rect cell{left + static_cast<int>(index % 4) * (cellWidth + kGap), gridTop + static_cast<int>(index / 4) * (cellHeight + kGap), cellWidth, cellHeight};
    const std::size_t step = first + index;
    if (step >= length)
    {
      g.Pixel(cell.x + cell.width / 2, cell.y + cell.height / 2, kShade);
      continue;
    }
    const auto& info = seq.steps[index];
    std::uint8_t velocity = 0;
    std::uint8_t late = 0;
    std::uint8_t hits = 1;
    for (std::size_t slot = 0; slot < counts[index] && picked >= 0; ++slot)
      if (notes[index][slot].note == picked && velocity == 0)
      {
        velocity = std::max<std::uint8_t>(notes[index][slot].velocity, 1);
        late = notes[index][slot].microstep;
        hits = notes[index][slot].hits;
      }
    const bool marked = info.held;  // selected: inverse
    const float flash = info.playing ? fx::Decay(now, animator.StepPlayedAt(index), kStepFlashMs) : 0.0f;
    if (marked) g.Fill(cell, kInk);
    else if (velocity != 0) g.Dither(cell, trackColor, DrumDensity(velocity));
    else if (info.hasEvents) g.Fill(Rect{cell.x, cell.y + cell.height - 2, cell.width, 2}, kDim);
    // HITS: the step cut into them, a black column before each later one; each starts with a solid
    // column, which reads through the lightest dither.
    if (velocity != 0 && hits > 1)
      for (int hit = 0; hit < hits; ++hit)
      {
        const int at = cell.x + cell.width * hit / hits;
        if (hit > 0) g.Fill(Rect{at - 1, cell.y, 1, cell.height}, kBlack);
        if (!marked) g.Fill(Rect{at, cell.y, 1, cell.height}, trackColor);
      }
    if (info.playing && !marked)
    {
      g.Dither(Rect{cell.x + 1, cell.y + 1, cell.width - 2, cell.height - 2}, kPlay, std::max(3, static_cast<int>(flash * 16.0f)));
      g.Stroke(cell, kPlay);
    }
    else if (!marked && velocity == 0) g.DottedHLine(cell.x, cell.y + cell.height - 1, cell.width, index % 4 == 0 ? kDim : kFaint, 1);
    // A hit off the beat: a tick along the bottom, where in the step it falls.
    if (velocity != 0 && late != 0)
      g.Fill(Rect{cell.x + (cell.width - 4) * late / (synth::kSequencerMicrostepCount - 1), cell.y + cell.height - 3, 4, 2}, marked ? kBlack : kInk);
    g.Text(cell.x + 2, cell.y + 2, Pad2(step + 1), marked ? kBlack : (velocity != 0 ? kInk : (index % 4 == 0 ? kDim : kFaint)), Font::Micro);
    // A vocal track: the word the step sings, under its number.
    if (const std::string word = StepWordName(controller, info.word); !word.empty() && cell.height >= 18)
      g.TextFit(cell.x + 2, cell.y + 10, cell.width - 3, word, marked ? kBlack : (velocity != 0 ? kInk : trackColor), Font::Micro);
  }
}

void SequenceScene(Gfx& g, const Controller& controller, Animator& animator, std::uint8_t page)
{
  const UiState& state = controller.State();
  const std::uint32_t now = animator.Now();
  const auto& sequencer = controller.HostView().Sequencer();
  const auto seq = sequencer.BuildUiState(state.track);
  const auto& track = seq.tracks[state.track];
  switch (page)
  {
    case 0:
    {
      // A vocal track's selected steps on the WORD lane: the word table, as the pads now lie.
      if (controller.StepWordPickerActive())
      {
        DrawWordPicker(g, controller);
        break;
      }
      // ROLL or STEP (the machine), drum and melodic tracks alike.
      if (controller.View() == SeqView::Roll) DrawPianoRoll(g, controller, animator, seq);
      else DrawStepMachine(g, controller, animator, seq);
      if (!track.enabled)
      {
        const Rect band{kContentX, kContentY + kContentHeight / 2 - 6, kContentWidth, 12};
        g.Fill(band, kBlack);
        g.TextAligned(band, "SEQUENCE OFF - SEQ > TRACK", (now / 500) % 2 ? kDim : kFaint, Font::Micro, Align::Center);
      }
      break;
    }
    case 1:
      for (std::size_t index = 0; index < kGridCount; ++index)
      {
        const Rect cell = Cell(index / kGridColumns, index % kGridColumns);
        if (index > track.patternCount)
        {
          g.Pixel(cell.x + cell.width / 2, cell.y + cell.height / 2, kShade);
          continue;
        }
        if (index == track.patternCount)
        {
          // The "new" slot breathes to invite a press.
          const float breath = 0.5f + 0.5f * std::sin(static_cast<float>(now) / 380.0f);
          g.DottedHLine(cell.x, cell.y + cell.height - 1, cell.width, kFaint);
          g.Text(cell.x + 3, cell.y + 2, "NEW", breath > 0.5f ? kDim : kFaint);
          g.DrawGlyph(cell.x + cell.width - 9, cell.y + 12, Glyph::Plus, breath > 0.5f ? kInk : kDim);
          GridRipple(g, animator, index, kTab);
          continue;
        }
        const bool active = index == track.activePattern;
        const bool queued = index == track.queuedPattern;
        const bool content = seq.patternHasEvents[index];
        Color ink = content ? kInk : kDim;
        if (active)
        {
          g.Fill(cell, kInk);
          ink = kBlack;
          const float landed = fx::Decay(now, animator.PatternChangedAt(state.track), 400);
          if (landed > 0.0f) fx::Ripple(g, cell, 1.0f - landed, kInk);
        }
        else if (content) g.Fill(Rect{cell.x, cell.y + cell.height - 2, cell.width, 2}, kDim);
        else g.DottedHLine(cell.x, cell.y + cell.height - 1, cell.width, kFaint);
        if (queued)
        {
          // Queued: marching ants, plus a bar counting down to the switch at the loop end.
          fx::MarchingAnts(g, Rect{cell.x - 1, cell.y - 1, cell.width + 2, cell.height + 2}, kPlay, now);
          const float remaining = 1.0f - seq.patternProgress;
          g.Fill(Rect{cell.x + 2, cell.y + cell.height - 4, static_cast<int>(remaining * static_cast<float>(cell.width - 4)), 2}, kPlay);
        }
        char label[8];
        std::snprintf(label, sizeof(label), "P%02u", static_cast<unsigned>(index + 1));
        g.Text(cell.x + 3, cell.y + 2, label, ink, Font::Small);
        if (active && seq.playing)
        {
          const float beat = fx::Decay(now, animator.BeatAt(), 160);
          g.DrawGlyph(cell.x + cell.width - 8 + static_cast<int>(beat * 2.0f), cell.y + 3, Glyph::Play, kBlack);
        }
        if (queued) g.Text(cell.x + 3, cell.y + 14, "NEXT", active ? kBlack : kPlay);
        else if (active) g.Text(cell.x + 3, cell.y + 14, std::to_string(track.populatedStepCount) + " STEPS", kBlack);
        GridRipple(g, animator, index, active ? kInk : kTab);
      }
      break;
    case 2:
    default:
    {
      char steps[8], swing[8], bpm[8];
      std::snprintf(steps, sizeof(steps), "%u", static_cast<unsigned>(track.stepCount));
      std::snprintf(swing, sizeof(swing), "%u%%", static_cast<unsigned>(seq.swing));
      std::snprintf(bpm, sizeof(bpm), "%u", static_cast<unsigned>(seq.bpm));
      const std::array<const char*, 4> labels{{"SEQ", "STEPS", "SWING", "BPM"}};
      const std::array<std::string, 4> values{{track.enabled ? "ON" : "OFF", steps, swing, bpm}};
      const std::array<float, 4> targets{{-1.0f, static_cast<float>(track.stepCount - 1) / static_cast<float>(synth::kSequencerMaxSteps - 1),
                                          static_cast<float>(seq.swing - 50) / 25.0f, static_cast<float>(seq.bpm - 30) / 270.0f}};
      for (std::size_t index = 0; index < 4; ++index)
      {
        const float fraction = targets[index] < 0.0f ? -1.0f : animator.Smooth(Animator::Key(labels[index], 911u), targets[index]);
        widgets::ParamCell(g, Cell(0, index), labels[index], values[index], fraction,
                           index == state.seqTrackFocus ? CellStyle::Focused : CellStyle::Normal, 0.0f, now);
        GridRipple(g, animator, index, kInk);
      }
      const Rect table = CellSpan(1, 0, 3, 4);
      const Host& host = controller.HostView();
      for (std::size_t row = 0; row < kTrackCount; ++row)
      {
        const int y = table.y + 4 + static_cast<int>(row) * 17;
        const auto& summary = seq.tracks[row];
        const bool currentTrack = row == state.track;
        const Color ink = currentTrack ? kInk : kDim;
        if (currentTrack) g.Fill(Rect{table.x - 2, y - 1, 15, 11}, TrackColor(row));
        g.Text(table.x, y, "T" + std::to_string(row + 1), currentTrack ? kBlack : TrackColor(row), Font::Small);
        g.Text(table.x + 22, y + 1, EngineShortName(host.EngineKind(row)), ink);
        char pattern[16];
        std::snprintf(pattern, sizeof(pattern), "P%02u/%02u", static_cast<unsigned>(summary.activePattern + 1), static_cast<unsigned>(summary.patternCount));
        g.Text(table.x + 74, y + 1, pattern, ink);
        // Step ruler: one tick per step, the playhead in green.
        for (std::size_t step = 0; step < kGridCount; ++step)
        {
          const int x = table.x + 120 + static_cast<int>(step) * 5;
          // A long pattern is cut in as many slices as there are ticks.
          const bool inRange = step < summary.stepCount;
          const bool head = seq.playing && inRange && step == (summary.stepCount <= kGridCount ? summary.currentStep : summary.currentStep * kGridCount / summary.stepCount);
          const Color color = inRange ? (currentTrack ? kDim : kFaint) : kShade;
          g.Fill(Rect{x, y + 2, 3, 5}, head ? kPlay : color);
        }
        if (!summary.enabled) g.Text(table.x + table.width - Gfx::Measure("OFF"), y + 1, "OFF", kRec);
        const float activity = animator.MeterPeak(row);
        if (activity > 0.02f) g.Dither(Rect{table.x - 5, y + 1, 2, 8}, kPlay, static_cast<int>(activity * 16.0f));
      }
      break;
    }
  }
}

// SETUP SYSTEM: a terminal-style status report that types itself out (on every visit).
void DrawSystemInfo(Gfx& g, const Controller& controller, Animator& animator, const Rect& panel)
{
  const Host& host = controller.HostView();
  const std::uint32_t now = animator.Now();
  const SystemInfo info = host.QuerySystem();
  int y = panel.y + 4;
  int line = 0;
  const float typed = fx::Clamp01(static_cast<float>(now - animator.CurrentTransition().start) / 600.0f);
  auto row = [&](const char* label, const std::string& value, Color color) {
    const float reveal = fx::Clamp01(typed * 5.0f - static_cast<float>(line));
    g.Text(panel.x, y, label, kDim);
    fx::TypeText(g, panel.x + 60, y, value, color, Font::Micro, reveal);
    y += 11;
    ++line;
  };
  row("VERSION", cardenza::build::kVersion, kInk);
  row("SD CARD", info.storageReady ? "READY" : "NOT FOUND", info.storageReady ? kPlay : kRec);
  // Internal RAM, and PSRAM beside it when there is some (one row: a fifth would run into the tabs).
  std::string memory = "N/A";
  if (info.freeHeap != 0 && info.totalPsram != 0)
    memory = std::to_string(info.freeHeap / 1024) + "K MIN " + std::to_string(info.minimumFreeHeap / 1024) + "K  PSRAM " +
             std::to_string(info.freePsram / 1024) + "K";
  else if (info.freeHeap != 0)
    memory = std::to_string(info.freeHeap / 1024) + "K FREE  MIN " + std::to_string(info.minimumFreeHeap / 1024) + "K";
  row("MEMORY", memory, kInk);
  // The Git hash (+ when built with local changes) and the UTC time of the build, month to minute.
  const std::string built = cardenza::build::kTimeUtc;
  row("BUILD", std::string(cardenza::build::kHash) + (cardenza::build::kDirty ? "+ " : " ") + built.substr(5, 11), kDim);
}

// SETUP LINK: what to do to link two devices, then the beat they share (the same box lit on every device at the same
// moment) and who is nearby.
void DrawLink(Gfx& g, const Controller& controller, Animator& animator, const Rect& area)
{
  const Host& host = controller.HostView();
  const LinkInfo info = host.QueryLink();
  const Device::Link::Status& link = info.status;
  const std::uint32_t now = animator.Now();
  const int x = area.x + 2;
  const int width = area.width - 4;
  int y = area.y + 4;
  const auto lines = [&](const char* title, Color color, const char* first, const char* second) {
    g.Text(x, y, title, color, Font::Large);
    g.Text(x, y + 22, first, kInk);
    g.Text(x, y + 33, second, kDim);
  };
  if (!link.running)
  {
    switch (info.waiting)
    {
      case LinkWait::Starting: return lines("STARTING", kDim, "ONE TEMPO, ONE BEAT, ONE PLAY KEY", "FOR ALL THE DEVICES NEARBY");
      case LinkWait::Playing: return lines("RESTS", kFn, "NOT WHILE THIS DEVICE PLAYS ALONE", "STOP, THEN LAY ONE ON THE OTHER");
      case LinkWait::Memory: return lines("NO MEMORY", kRec, "THIS PROJECT NEEDS IT ALL", "TRIED AGAIN WHEN SOME IS FREE");
      case LinkWait::NoRadio: return lines("NO RADIO", kRec, "THE RADIO DOES NOT START", "TURN LINK OFF AND ON AGAIN");
      case LinkWait::Guide: return lines("LATER", kDim, "AFTER THE LESSON", "");
      case LinkWait::None:
      default: return lines("LINK IS OFF", kDim, "ONE TEMPO, ONE BEAT, ONE PLAY KEY", "FOR ALL THE DEVICES NEARBY");
    }
  }
  const bool linked = link.members > 1;
  if (linked)
  {
    const std::string title = std::to_string(link.members) + " LINKED";
    g.Text(x, y, title, link.inStep ? kInk : kDim, Font::Large);
    // The bar the devices share, a box a beat.
    const std::int64_t since = static_cast<std::int64_t>(synth::SynthSequencer::ClockMicros()) - link.beatZeroMicros;
    const std::int64_t beatMicros = 60000000000LL / static_cast<std::int64_t>(std::max<std::uint32_t>(1000, link.milliBpm));
    const int beat = link.playing && since >= 0 ? static_cast<int>(since / beatMicros % 4) : -1;
    constexpr int kBox = 14;
    for (int index = 0; index < 4; ++index)
    {
      const Rect box{x + width - (4 - index) * (kBox + 3) + 3, y, kBox, kBox};
      if (index == beat) g.Fill(box, index == 0 ? kPlay : kInk);
      else g.Dither(box, kFaint, 6);
    }
  }
  else if (link.members == 1)
  {
    g.Text(x, y, "OUT OF REACH", (now / 600) % 2 ? kInk : kDim);
    g.Text(x, y + 11, "THE OTHER ONE COMES BACK BY ITSELF", kDim);
  }
  else if (link.peerCount == 0)
  {
    g.Text(x, y, "NOBODY NEARBY", (now / 600) % 2 ? kInk : kDim);
    g.Text(x, y + 11, "LINK ON THERE, AND NOT PLAYING?", kDim);
  }
  else
  {
    // Two devices, one coming down on the other.
    const int drop = link.peers[0].near ? 6 : std::min(static_cast<int>(now / 90 % 24) / 2, 6);
    const Rect lower{x + width - 30, y + 13, 30, 5};
    g.Fill(Rect{lower.x, lower.y - 12 + drop, lower.width, lower.height}, kInk);
    g.Dither(lower, kTab, 8);
    g.Text(x, y, "CHOOSE A DEVICE, OR LAY", kInk);
    g.Text(x, y + 11, "ONE ON THE OTHER", kInk);
  }
  // The devices nearby, each on its GRID key: the name, and along the bottom how loud it is here.
  for (std::size_t row = 0; kLinkFirstCell + row < kGridCount; ++row)
  {
    const std::size_t index = kLinkFirstCell + row;
    const Rect cell = Cell(index / kGridColumns, index % kGridColumns);
    if (row >= link.peerCount)
    {
      g.Pixel(cell.x + cell.width / 2, cell.y + cell.height / 2, kShade);
      continue;
    }
    const Device::Link::Peer& peer = link.peers[row];
    const bool asked = peer.id == link.waiting;
    const bool held = controller.State().gridDown[index];
    if (held || peer.linked) g.Fill(cell, held ? kInk : kPlay);
    else if (asked) fx::MarchingAnts(g, cell, kFn, now);
    else g.Stroke(cell, kFaint);
    const Color ink = held || peer.linked ? kBlack : kInk;
    // Two lines: a name is at most 12 characters, the end of it (the board's own four) the part that tells two apart.
    const std::string name = peer.name;
    const std::size_t space = name.rfind(' ');
    const std::string first = space == std::string::npos ? name.substr(0, 7) : name.substr(0, space);
    const std::string second = space == std::string::npos ? name.substr(std::min<std::size_t>(7, name.size())) : name.substr(space + 1);
    g.TextFit(cell.x + 3, cell.y + 2, cell.width - 5, asked ? "ASKING" : first, asked ? kFn : peer.linked || held ? ink : kDim);
    g.TextFit(cell.x + 3, cell.y + 11, cell.width - 5, second, ink);
    const int full = cell.width - 6;
    const int loud = std::clamp((peer.rssi + 90) * full / 80, 1, full);
    g.HLine(cell.x + 3, cell.y + cell.height - 3, loud, ink);
  }
}

void ProjectScene(Gfx& g, const Controller& controller, Animator& animator, std::uint8_t page)
{
  const UiState& state = controller.State();
  const Host& host = controller.HostView();
  const std::uint32_t now = animator.Now();
  const auto seq = host.Sequencer().BuildUiState(state.track);
  switch (page)
  {
    case 0:
    {
      const std::array<const char*, 3> actions{{"SAVE", "LOAD", "NEW"}};
      for (std::size_t index = 0; index < actions.size(); ++index)
      {
        widgets::ActionCell(g, Cell(0, index), actions[index], state.gridDown[index], kDim);
        GridRipple(g, animator, index, kInk);
      }
      char bpm[8], swing[8];
      std::snprintf(bpm, sizeof(bpm), "%u", static_cast<unsigned>(seq.bpm));
      std::snprintf(swing, sizeof(swing), "%u%%", static_cast<unsigned>(seq.swing));
      const float beat = seq.playing ? fx::Decay(now, animator.BeatAt(), 150) : 0.0f;
      widgets::ParamCell(g, Cell(1, 0), "BPM", bpm, animator.Smooth(Animator::Key("proj-bpm"), static_cast<float>(seq.bpm - 30) / 270.0f),
                         state.projectFocus == 4 ? CellStyle::Focused : CellStyle::Normal, beat * 0.6f, now);
      widgets::ParamCell(g, Cell(1, 1), "SWING", swing, animator.Smooth(Animator::Key("proj-swing"), static_cast<float>(seq.swing - 50) / 25.0f),
                         state.projectFocus == 5 ? CellStyle::Focused : CellStyle::Normal, 0.0f, now);
      widgets::ActionCell(g, Cell(1, 2), "TAP", state.gridDown[6], kDim);
      // PLAY: a switch, LOOP (each track loops its pattern) or SONG (the arrangement plays).
      const bool song = controller.PlaysSong();
      widgets::ParamCell(g, Cell(1, 3), "PLAY", song ? "SONG" : "LOOP", song ? 1.0f : 0.0f, CellStyle::Normal, 0.0f, now);
      for (std::size_t index = 4; index < 8; ++index) GridRipple(g, animator, index, kInk);
      const Rect info = CellSpan(2, 0, 2, 4);
      const std::string name = state.projectName.empty() ? std::string("UNTITLED") : state.projectName;
      const int x = fx::DecodeText(g, info.x, info.y + 2, name, state.projectName.empty() ? kDim : kInk, Font::Large,
                                   fx::Progress(now, animator.ProjectChangedAt(), 500), animator.ProjectChangedAt() + now / 60, info.width - 60);
      if (state.dirty) g.Text(x + 6, info.y + 6, "UNSAVED", (now / 700) % 2 ? kFn : kDim);
      else if (!state.projectName.empty()) g.Text(x + 6, info.y + 6, "SAVED", kDim);
      for (std::size_t track = 0; track < kTrackCount; ++track)
      {
        const int column = static_cast<int>(track % 2);
        const int row = static_cast<int>(track / 2);
        const int tx = info.x + column * (info.width / 2);
        const int ty = info.y + 24 + row * 12;
        const float activity = animator.MeterPeak(track);
        g.Text(tx, ty, "T" + std::to_string(track + 1), activity > 0.3f ? kInk : TrackColor(track));
        const auto* engine = host.Engine(track);
        g.Text(tx + 16, ty, EngineCode(host.EngineKind(track)), kDim);
        if (engine != nullptr) g.TextFit(tx + 40, ty, info.width / 2 - 44, engine->CurrentPresetName(), kInk);
      }
      break;
    }
    case 1:
    {
      const Rect list{kContentX, kContentY, kContentWidth - 8, kContentHeight};
      if (state.projects.empty())
      {
        g.TextAligned(list, "NO PROJECTS ON THE CARD", (now / 600) % 2 ? kDim : kFaint, Font::Micro, Align::Center);
        break;
      }
      const std::size_t visible = 10;
      const std::size_t first = state.fileCursor >= visible ? state.fileCursor - visible + 1 : 0;
      // The highlight bar glides between rows.
      const float barY = animator.Smooth(Animator::Key("files-cursor"), static_cast<float>(list.y + 1 + static_cast<int>(state.fileCursor - first) * 10), 45.0f);
      g.Fill(Rect{list.x, static_cast<int>(std::lround(barY)), list.width, 9}, kInk);
      for (std::size_t row = 0; row < visible && first + row < state.projects.size(); ++row)
      {
        const std::size_t index = first + row;
        const int y = list.y + 2 + static_cast<int>(row) * 10;
        const bool covered = std::abs(static_cast<float>(y - 1) - barY) < 5.0f;
        const bool current = state.projects[index] == state.projectName;
        g.Text(list.x + 2, y, current ? ">" : " ", covered ? kBlack : kTab);
        g.TextFit(list.x + 10, y, list.width - 12, state.projects[index], covered ? kBlack : kInk);
      }
      widgets::ScrollIndicator(g, Rect{kContentRight - 2, kContentY + 1, 1, kContentHeight - 2}, first, visible, state.projects.size());
      break;
    }
  }
}

// TAPE: the song as a strip of tape. Columns are song rows (time runs left to right), rows are tracks,
// exactly as on the GRID keys. The playing row carries a moving tape head.
void TapeScene(Gfx& g, const Controller& controller, Animator& animator)
{
  const UiState& state = controller.State();
  const Host& host = controller.HostView();
  const std::uint32_t now = animator.Now();
  const auto& sequencer = host.Sequencer();
  const auto seq = sequencer.BuildUiState(state.track);
  const std::size_t length = seq.songLength;
  for (std::size_t column = 0; column < kGridColumns; ++column)
  {
    const std::size_t row = state.songScroll + column;
    const Rect top = Cell(0, column);
    const Rect bottom = Cell(kRows - 1, column);
    const Rect span{top.x, top.y, top.width, bottom.y + bottom.height - top.y};
    if (row > length || row >= synth::kSongMaxRows)
    {
      g.Pixel(span.x + span.width / 2, span.y + span.height / 2, kShade);
      continue;
    }
    if (row == length)
    {
      // The empty column after the song: press to append a row.
      const float breath = 0.5f + 0.5f * std::sin(static_cast<float>(now) / 380.0f);
      g.DottedVLine(span.x, span.y, span.height, kFaint, 2);
      g.Text(span.x + 4, span.y + 2, "ROW", breath > 0.5f ? kDim : kFaint);
      g.DrawGlyph(span.x + span.width / 2 - 2, span.y + span.height / 2 - 3, Glyph::Plus, breath > 0.5f ? kInk : kDim);
      for (std::size_t track = 0; track < kRows; ++track) GridRipple(g, animator, track * kGridColumns + column, kTab);
      continue;
    }
    const synth::SongRow songRow = sequencer.SongRowAt(row);
    const bool playingRow = seq.songPlaying && row == seq.songRow;
    const bool cued = seq.songCueRow == row;
    if (playingRow)
    {
      // Tape head: a green line sweeps through the row while it plays.
      g.Dither(span, kPlay, 2);
      const int head = span.x + static_cast<int>(seq.songRowProgress * static_cast<float>(span.width - 1));
      g.VLine(head, span.y, span.height, kPlay);
    }
    if (cued) fx::MarchingAnts(g, Rect{span.x - 2, span.y - 2, span.width + 4, span.height + 4}, kFn, now);
    for (std::size_t track = 0; track < kRows; ++track)
    {
      const Rect cell = Cell(track, column);
      const int pattern = songRow.patterns[track];
      const bool cursor = row == state.songRow && track == state.songTrack;
      Color ink = pattern < 0 ? kFaint : kInk;
      if (cursor)
      {
        g.Fill(cell, kInk);
        ink = kBlack;
      }
      else if (pattern >= 0)
        g.Fill(Rect{cell.x, cell.y + cell.height - 2, cell.width, 2}, playingRow ? kPlay : TrackColor(track));
      else g.DottedHLine(cell.x, cell.y + cell.height - 1, cell.width, kFaint);
      if (track == 0)
      {
        // Row number and length (bars) ride in the first track's cell.
        char label[16];
        std::snprintf(label, sizeof(label), "%02u", static_cast<unsigned>(row + 1));
        g.Text(cell.x + 3, cell.y + 2, label, cursor ? kBlack : (playingRow ? kPlay : kDim));
        std::snprintf(label, sizeof(label), "x%u", static_cast<unsigned>(songRow.repeats));
        const int barsX = cell.x + cell.width - Gfx::Measure(label) - 2;
        // While the cursor edits the row length (BARS lane), its bar count is the highlighted value.
        if (state.songLane == 1 && row == state.songRow)
        {
          g.Fill(Rect{barsX - 2, cell.y + 1, Gfx::Measure(label) + 4, 9}, kFn);
          g.Text(barsX, cell.y + 2, label, kBlack);
        }
        else g.Text(barsX, cell.y + 2, label, cursor ? kBlack : kFn);
      }
      else g.Text(cell.x + 3, cell.y + 2, "T" + std::to_string(track + 1), cursor ? kBlack : TrackColor(track));
      char name[8];
      if (pattern < 0) std::snprintf(name, sizeof(name), "--");
      else std::snprintf(name, sizeof(name), "P%02d", pattern + 1);
      g.Text(cell.x + 3, cell.y + 12, name, ink, Font::Small);
      if (cursor) fx::MarchingAnts(g, Rect{cell.x - 1, cell.y - 1, cell.width + 2, cell.height + 2}, kInk, now);
      GridRipple(g, animator, track * kGridColumns + column, cursor ? kInk : kTab);
    }
  }
  if (length == 0)
  {
    const Rect hint{kContentX + 60, kContentY + kContentHeight / 2 - 10, kContentWidth - 60, 20};
    g.TextAligned(hint, "TAP THE + COLUMN ON THE GRID", (now / 600) % 2 ? kDim : kFaint, Font::Micro, Align::Center);
  }
  // Mode badge, bottom right of the tape: what PLAY plays (SONG needs a row).
  const bool song = controller.PlaysSong();
  const char* mode = song ? "SONG" : "LOOP";
  const Rect badge{kContentRight - Gfx::Measure(mode) - 4, kContentBottom - 9, Gfx::Measure(mode) + 4, 9};
  g.Fill(badge, song ? kFn : kFaint);
  g.Text(badge.x + 2, badge.y + 1, mode, kBlack);
}

void MixScene(Gfx& g, const Controller& controller, Animator& animator)
{
  const UiState& state = controller.State();
  const Host& host = controller.HostView();
  const std::uint32_t now = animator.Now();
  const auto seq = host.Sequencer().BuildUiState(state.track);
  for (std::size_t track = 0; track < kTrackCount; ++track)
  {
    const Rect top = Cell(0, track);
    const Rect bottom = Cell(3, track);
    const bool focused = state.mixFocus == track;
    // ADD / SUB change the focused track's level or pan (a second press on its top cell switches):
    // the ants frame the one they change.
    const bool panLane = state.mixLane == kMixPan;
    const bool audible = host.TrackAudible(track);
    const Rect fader{top.x + 1, top.y + 1, 9, bottom.y + bottom.height - top.y - 2};
    const float level = animator.Smooth(Animator::Key("mix-level", static_cast<std::uint32_t>(track)), static_cast<float>(host.TrackLevel(track)) / 100.0f);
    widgets::Fader(g, fader, level, audible ? kInk : kFaint, focused && !panLane);
    if (focused && !panLane) fx::MarchingAnts(g, Rect{fader.x - 1, fader.y - 1, fader.width + 2, fader.height + 2}, TrackColor(track), now);
    // Activity meter with a falling peak marker.
    const float activity = animator.Smooth(Animator::Key("mix-act", static_cast<std::uint32_t>(track)), host.TrackActivity(track), 35.0f);
    const int meter = static_cast<int>(activity * static_cast<float>(fader.height));
    const Rect meterRect{fader.x + fader.width + 2, fader.y + fader.height - meter, 2, meter};
    g.Fill(meterRect, audible ? kPlay : kFaint);
    const int peakY = fader.y + fader.height - static_cast<int>(animator.MeterPeak(track) * static_cast<float>(fader.height));
    if (animator.MeterPeak(track) > 0.02f) g.HLine(fader.x + fader.width + 1, peakY, 4, audible ? kInk : kFaint);

    const int x = top.x + 17;
    const int width = top.x + top.width - x;
    const std::string label = "T" + std::to_string(track + 1);
    if (focused)
    {
      g.Fill(Rect{x - 2, top.y, width + 2, 10}, TrackColor(track));
      g.Text(x, top.y + 2, label, kBlack);
    }
    else g.Text(x, top.y + 2, label, TrackColor(track));
    g.TextFit(x + 15, top.y + 2, width - 15, EngineCode(host.EngineKind(track)), focused ? kBlack : kDim);
    const int panValue = host.TrackPan(track);
    g.Text(x, top.y + 13, panLane ? PanText(panValue) : std::to_string(host.TrackLevel(track)) + "%", audible ? kInk : kDim, Font::Small);
    // The pan, under the top cell: a line from left to right with the centre marked, the track's block
    // where it sits.
    const Rect panBar{x, top.y + top.height + 1, width - 3, 3};
    const float pan = animator.Smooth(Animator::Key("mix-pan", static_cast<std::uint32_t>(track)),
                                      static_cast<float>(panValue - kPanLeft) / static_cast<float>(kPanRight - kPanLeft));
    g.HLine(panBar.x, panBar.y + 1, panBar.width, kFaint);
    g.VLine(panBar.x + panBar.width / 2, panBar.y, panBar.height, kDim);
    const int panAt = panBar.x + static_cast<int>(pan * static_cast<float>(panBar.width - 5) + 0.5f);
    g.Fill(Rect{panAt, panBar.y, 5, panBar.height}, audible ? TrackColor(track) : kDim);
    if (focused && panLane) fx::MarchingAnts(g, Rect{panBar.x - 2, panBar.y - 2, panBar.width + 4, panBar.height + 4}, TrackColor(track), now);

    const auto badge = [&](std::size_t row) { const Rect cell = Cell(row, track); return Rect{x - 2, cell.y + 4, width + 2, 13}; };
    const std::array<bool, 3> states{{host.TrackMuted(track), host.TrackSoloed(track), seq.tracks[track].enabled}};
    const std::array<const char*, 3> names{{"MUTE", "SOLO", "SEQ"}};
    const std::array<Color, 3> colors{{kRec, kFn, kDim}};
    for (std::size_t kind = 0; kind < 3; ++kind)
    {
      // Toggling pops the badge and throws a ripple.
      const float pop = fx::Decay(now, animator.MixToggledAt(track, kind), 300);
      Rect rect = badge(kind + 1);
      if (pop > 0.0f)
      {
        const int grow = static_cast<int>(fx::EaseOutBack(1.0f - pop) * 2.0f * pop);
        rect = Rect{rect.x - grow, rect.y - grow, rect.width + grow * 2, rect.height + grow * 2};
        fx::Ripple(g, rect, 1.0f - pop, colors[kind] == kDim ? kInk : colors[kind]);
      }
      widgets::Badge(g, rect, names[kind], states[kind], colors[kind]);
    }
    for (std::size_t row = 0; row < kRows; ++row) GridRipple(g, animator, row * kGridColumns + track, kInk);
  }
}

// SESSION: the clip grid. Columns are the tracks (in their colors), rows are pattern slots. Each
// cell shows its pattern's steps as ticks; the playing pattern of a track carries a moving playhead
// and a green wash, a queued one crawling yellow ants, the next free slot a "+" to create it.
void SessionScene(Gfx& g, const Controller& controller, Animator& animator)
{
  const UiState& state = controller.State();
  const Host& host = controller.HostView();
  const std::uint32_t now = animator.Now();
  const auto& sequencer = host.Sequencer();
  const auto seq = sequencer.BuildUiState(state.track);
  for (std::size_t index = 0; index < kGridCount; ++index)
  {
    const std::size_t track = index % kGridColumns;
    const std::size_t pattern = state.sessionScroll + index / kGridColumns;
    const Rect cell = Cell(index / kGridColumns, track);
    const auto& summary = seq.tracks[track];
    const Color color = TrackColor(track);
    g.Fill(Rect{cell.x - 2, cell.y, 1, cell.height}, color);
    if (pattern >= summary.patternCount)
    {
      if (pattern == summary.patternCount && pattern < synth::kSequencerMaxPatternCount)
      {
        g.DottedHLine(cell.x, cell.y, cell.width, kFaint);
        g.DottedHLine(cell.x, cell.y + cell.height - 1, cell.width, kFaint);
        g.TextAligned(cell, "+", kDim, Font::Small, Align::Center);
      }
      else g.Pixel(cell.x + cell.width / 2, cell.y + cell.height / 2, kShade);
      GridRipple(g, animator, index, kInk);
      continue;
    }
    const bool active = pattern == summary.activePattern;
    const bool playing = active && seq.playing && !summary.songSilent;
    const bool queued = pattern == summary.queuedPattern;
    const bool audible = summary.enabled && !summary.muted && host.TrackAudible(track);
    if (playing) g.Dither(cell, kPlay, 3);
    if (active) g.Stroke(cell, color);
    const std::uint16_t mask = sequencer.PatternStepMask(track, pattern);
    char name[12];
    std::snprintf(name, sizeof(name), "P%02u", static_cast<unsigned>(pattern + 1));
    g.Text(cell.x + 3, cell.y + 3, name, active ? color : (mask != 0 ? kInk : kDim));
    if (playing) g.DrawGlyph(cell.x + cell.width - 9, cell.y + 3, Glyph::Play, kPlay);
    else if (queued && (now / 250) % 2 == 0) g.Text(cell.x + cell.width - Gfx::Measure("NXT") - 3, cell.y + 3, "NXT", kFn);
    // Steps as ticks: filled where the pattern has notes, the playhead in white.
    const int left = cell.x + 3;
    const int span = cell.width - 6;
    for (std::size_t step = 0; step < summary.stepCount && step < synth::kSequencerStepCount; ++step)
    {
      const int x = left + static_cast<int>(step) * span / static_cast<int>(synth::kSequencerStepCount);
      const bool on = ((mask >> step) & 1u) != 0;
      const bool head = playing && step == (summary.stepCount <= synth::kSequencerStepCount ? summary.currentStep : summary.currentStep * synth::kSequencerStepCount / summary.stepCount);
      if (head) g.Fill(Rect{x, cell.y + 13, 2, 7}, kInk);
      else if (on) g.Fill(Rect{x, cell.y + 15, 2, 5}, audible ? color : kDim);
      else g.Pixel(x, cell.y + 19, kFaint);
    }
    if (queued) fx::MarchingAnts(g, Rect{cell.x - 1, cell.y - 1, cell.width + 2, cell.height + 2}, kFn, now);
    GridRipple(g, animator, index, kInk);
  }
  // The cursor glides like every focus frame.
  if (state.sessionPattern >= state.sessionScroll && state.sessionPattern < state.sessionScroll + kRows)
  {
    const Rect target = Cell(state.sessionPattern - state.sessionScroll, state.sessionTrack);
    const std::uint32_t key = Animator::Key("session-focus");
    const int x = static_cast<int>(std::lround(animator.Smooth(key, static_cast<float>(target.x), 50.0f)));
    const int y = static_cast<int>(std::lround(animator.Smooth(key + 1, static_cast<float>(target.y), 50.0f)));
    fx::MarchingAnts(g, Rect{x - 2, y - 2, target.width + 4, target.height + 4}, kInk, now);
  }
  widgets::ScrollIndicator(g, Rect{kContentRight, kContentY + 1, 1, kContentHeight - 2}, state.sessionScroll, kRows, synth::kSequencerMaxPatternCount);
}

// SENDS: one column per track (like MIX), one row per effect: filter, chorus, delay send, reverb
// send. A cell glows at its right edge while its track sounds into an open send.
void SendsScene(Gfx& g, const Controller& controller, Animator& animator)
{
  const UiState& state = controller.State();
  const Host& host = controller.HostView();
  const std::uint32_t now = animator.Now();
  for (std::size_t index = 0; index < kGridCount; ++index)
  {
    const std::size_t row = index / kGridColumns;
    const std::size_t track = index % kGridColumns;
    const Rect cell = Cell(row, track);
    const auto* engine = host.Engine(track);
    const std::string label = "T" + std::to_string(track + 1) + " " + kSendTags[row];
    synth::SynthParameterInfo info;
    if (engine == nullptr || !engine->GetParameterInfo(kSendIds[row], info))
    {
      widgets::ParamCell(g, cell, label, "--", -1.0f, CellStyle::Disabled);
      continue;
    }
    const bool focused = state.sendsFocus == index;
    const bool off = info.value == info.defaultValue;
    const CellStyle style = focused ? CellStyle::Focused : off ? CellStyle::Disabled : CellStyle::Normal;
    g.Fill(Rect{cell.x - 2, cell.y, 1, cell.height}, TrackColor(track));
    const std::string text = engine->DescribeParameterValue(kSendIds[row]);
    const std::uint32_t key = Animator::Key(kSendIds[row], static_cast<std::uint32_t>(track) * 53u + 5u);
    if (row == 0)
    {
      // The DJ filter is bipolar: low-pass to the left of the centre tick, high-pass to the right.
      widgets::ParamCell(g, cell, label, text, -1.0f, style, 0.0f, now, false);
      const float value = animator.Smooth(key, static_cast<float>(info.value - synth::fx::kFilterCenter) / 64.0f, 60.0f);
      widgets::BipolarBar(g, Rect{cell.x + 3, cell.y + cell.height - 2, cell.width - 5, 2}, value, kInk, kFaint);
    }
    else
    {
      const float fraction = animator.Smooth(key, static_cast<float>(info.value - info.minValue) / static_cast<float>(info.maxValue - info.minValue), 60.0f);
      widgets::ParamCell(g, cell, label, text, fraction, style, 0.0f, now, false);
    }
    const float activity = host.TrackAudible(track) ? host.TrackActivity(track) : 0.0f;
    if (!off && activity > 0.02f) g.Dither(Rect{cell.x + cell.width - 3, cell.y + 1, 2, cell.height - 2}, kTab, static_cast<int>(4.0f + activity * 12.0f));
    GridRipple(g, animator, index, kInk);
  }
  const Rect focus = Cell(state.sendsFocus / kGridColumns, state.sendsFocus % kGridColumns);
  const std::uint32_t key = Animator::Key("sends-focus");
  const int x = static_cast<int>(std::lround(animator.Smooth(key, static_cast<float>(focus.x), 50.0f)));
  const int y = static_cast<int>(std::lround(animator.Smooth(key + 1, static_cast<float>(focus.y), 50.0f)));
  fx::MarchingAnts(g, Rect{x - 1, y - 1, focus.width + 2, focus.height + 2}, kInk, now);
}

std::string MasterFxText(const Host& host, std::size_t param)
{
  using synth::fx::MasterParam;
  const int value = host.MasterFx(param);
  switch (static_cast<MasterParam>(param))
  {
    case MasterParam::DelayTime: return synth::fx::kDelayDivisions[static_cast<std::size_t>(std::clamp(value, 0, 11))];
    case MasterParam::EqLow:
    case MasterParam::EqHigh:
    {
      const int db = (value - 64) * 12 / 64;
      return (db > 0 ? "+" : "") + std::to_string(db) + "DB";
    }
    case MasterParam::Compressor:
    case MasterParam::Tape:
      return value == 0 ? "OFF" : std::to_string(value);
    default: return std::to_string(value);
  }
}

// FX: the master bus. Row 0 delay (time synced to the tempo), row 1 reverb, row 2 the master
// compressor, EQ and tape saturation; row 3 draws what the two buses are doing.
void FxScene(Gfx& g, const Controller& controller, Animator& animator)
{
  using synth::fx::MasterParam;
  const UiState& state = controller.State();
  const Host& host = controller.HostView();
  const std::uint32_t now = animator.Now();
  static constexpr std::array<const char*, synth::fx::kMasterParamCount> kLabels{{
      "DELAY", "FDBK", "TONE", "RETURN", "REVERB", "DAMP", "LOCUT", "RETURN", "COMP", "LOW", "HIGH", "TAPE"}};
  for (std::size_t param = 0; param < synth::fx::kMasterParamCount; ++param)
  {
    const auto& info = synth::fx::kMasterParams[param];
    const Rect cell = Cell(param / kGridColumns, param % kGridColumns);
    const int value = host.MasterFx(param);
    const bool focused = state.fxFocus == param;
    const bool eq = param == static_cast<std::size_t>(MasterParam::EqLow) || param == static_cast<std::size_t>(MasterParam::EqHigh);
    const std::uint32_t key = Animator::Key("master-fx", static_cast<std::uint32_t>(param));
    if (eq)
    {
      widgets::ParamCell(g, cell, kLabels[param], MasterFxText(host, param), -1.0f, focused ? CellStyle::Focused : CellStyle::Normal, 0.0f, now, false);
      widgets::BipolarBar(g, Rect{cell.x + 3, cell.y + cell.height - 2, cell.width - 5, 2},
                          animator.Smooth(key, static_cast<float>(value - 64) / 64.0f, 60.0f), kInk, kFaint);
    }
    else
    {
      const float fraction = animator.Smooth(key, static_cast<float>(value - info.minValue) / static_cast<float>(info.maxValue - info.minValue), 60.0f);
      widgets::ParamCell(g, cell, kLabels[param], MasterFxText(host, param), fraction, focused ? CellStyle::Focused : CellStyle::Normal, 0.0f, now, false);
    }
    GridRipple(g, animator, param, kInk);
  }
  const Rect focus = Cell(state.fxFocus / kGridColumns, state.fxFocus % kGridColumns);
  const std::uint32_t focusKey = Animator::Key("fx-focus");
  const int fx0 = static_cast<int>(std::lround(animator.Smooth(focusKey, static_cast<float>(focus.x), 50.0f)));
  const int fy0 = static_cast<int>(std::lround(animator.Smooth(focusKey + 1, static_cast<float>(focus.y), 50.0f)));
  fx::MarchingAnts(g, Rect{fx0 - 1, fy0 - 1, focus.width + 2, focus.height + 2}, kInk, now);

  // Delay: the echo train at the current tempo, each repeat quieter by the feedback.
  const Rect delayArea = CellSpan(3, 0, 1, 2);
  const auto seq = host.Sequencer().BuildUiState(state.track);
  const int division = std::clamp(host.MasterFx(static_cast<std::size_t>(MasterParam::DelayTime)), 0, 11);
  const float delayMs = synth::fx::kDelaySixteenths[static_cast<std::size_t>(division)] * 15000.0f / static_cast<float>(std::max<std::uint16_t>(seq.bpm, 30));
  const float feedback = static_cast<float>(host.MasterFx(static_cast<std::size_t>(MasterParam::DelayFeedback))) / 127.0f * 0.95f;
  const float delayReturn = host.FxReturnLevel(synth::fx::kBusDelay);
  char delayLabel[24];
  std::snprintf(delayLabel, sizeof(delayLabel), "%dMS", static_cast<int>(delayMs));
  g.Text(delayArea.x + 1, delayArea.y, delayLabel, kDim);
  const float spanMs = 2000.0f;
  float amplitude = 1.0f;
  for (int repeat = 0; repeat < 24 && amplitude > 0.04f; ++repeat)
  {
    const int x = delayArea.x + 1 + static_cast<int>(static_cast<float>(repeat) * delayMs / spanMs * static_cast<float>(delayArea.width - 2));
    if (x >= delayArea.x + delayArea.width) break;
    const int height = std::max(1, static_cast<int>(amplitude * static_cast<float>(delayArea.height - 9)));
    g.VLine(x, delayArea.y + delayArea.height - height, height, repeat == 0 ? kInk : kTab);
    amplitude *= feedback;
  }
  if (!host.FxBusAvailable(synth::fx::kBusDelay)) g.Text(delayArea.x + delayArea.width - Gfx::Measure("NO MEM"), delayArea.y, "NO MEM", kRec);
  else if (delayReturn > 0.01f) g.Dither(Rect{delayArea.x + delayArea.width - 4, delayArea.y, 3, delayArea.height}, kTab, static_cast<int>(4.0f + delayReturn * 12.0f));

  // Reverb: the decay curve for the current size, its top cut by the damping.
  const Rect reverbArea = CellSpan(3, 2, 1, 2);
  const float size = static_cast<float>(host.MasterFx(static_cast<std::size_t>(MasterParam::ReverbSize))) / 127.0f;
  const float seconds = 0.3f * std::pow(20.0f, size);
  const float damp = static_cast<float>(host.MasterFx(static_cast<std::size_t>(MasterParam::ReverbDamp))) / 127.0f;
  char reverbLabel[24];
  std::snprintf(reverbLabel, sizeof(reverbLabel), "%.1fS", static_cast<double>(std::min(seconds, 99.0f)));
  g.Text(reverbArea.x + 1, reverbArea.y, reverbLabel, kDim);
  const Rect curve{reverbArea.x + 1, reverbArea.y + 8, reverbArea.width - 6, reverbArea.height - 8};
  int previousY = curve.y;
  for (int column = 0; column < curve.width; ++column)
  {
    const float t = static_cast<float>(column) / static_cast<float>(curve.width) * 6.0f;  // 0..6 s
    const float level = std::max(0.0f, 1.0f - t / std::max(0.1f, seconds));  // -60 dB at the decay time
    const int y = curve.y + curve.height - 1 - static_cast<int>(level * (1.0f - 0.4f * damp) * static_cast<float>(curve.height - 1));
    g.Dither(Rect{curve.x + column, y, 1, curve.y + curve.height - y}, kTab, 4);
    if (column > 0) g.Line(curve.x + column - 1, previousY, curve.x + column, y, kInk);
    previousY = y;
  }
  const float reverbReturn = host.FxReturnLevel(synth::fx::kBusReverb);
  if (!host.FxBusAvailable(synth::fx::kBusReverb)) g.Text(reverbArea.x + reverbArea.width - Gfx::Measure("NO MEM"), reverbArea.y, "NO MEM", kRec);
  else if (reverbReturn > 0.01f) g.Dither(Rect{reverbArea.x + reverbArea.width - 4, reverbArea.y, 3, reverbArea.height}, kTab, static_cast<int>(4.0f + reverbReturn * 12.0f));
}

}  // namespace

// A menu tile's text starts 3 pixels in and may run to 4 from its right edge: eight characters fit
// (the singer BUILT-IN was cut to BUILT-.), the last glyph's ink a pixel clear of the outline.
constexpr int kMenuTextRight = 4;

void MenuContent(Gfx& g, const Controller& controller, Animator& animator, float t)
{
  // One tile per item, on the GRID key that runs it: the name, what it acts on (or its state), and
  // the FN shortcut in yellow at the top right. Row 3 is the same on every screen.
  const std::uint32_t now = animator.Now();
  const MenuItems menu = controller.Menu();
  for (std::size_t index = 0; index < kGridCount; ++index)
  {
    const std::size_t row = index / kGridColumns;
    const std::size_t column = index % kGridColumns;
    const float tileT = fx::EaseOutBack(fx::Clamp01(t * 1.8f - static_cast<float>(row + column) * 0.09f));
    Rect tile = Cell(row, column);
    tile.y -= static_cast<int>((1.0f - tileT) * 8.0f);
    const MenuItem& item = menu[index];
    if (item.action == MenuAction::None)
    {
      g.Pixel(tile.x + tile.width / 2, tile.y + tile.height / 2, kShade);
      continue;
    }
    const bool usable = item.available;
    // The item just run: solid FN yellow while its key is held and a moment after, so the press is
    // seen on the tile it belongs to (the result is in the footer).
    const auto& press = controller.State().menuPress;
    const bool lit = usable && press.index == index && (press.down || (press.releasedAt != 0 && now - press.releasedAt < kMenuPressMs));
    g.Fill(tile, kBlack);
    if (lit)
    {
      g.Fill(tile, kFn);
      const Color ink = kBlack;
      int keyWidth = 0;
      if (item.key != nullptr)
      {
        keyWidth = Gfx::Measure(item.key) + 3;
        g.Text(tile.x + tile.width - keyWidth, tile.y + 2, item.key, ink);
      }
      g.TextFit(tile.x + 3, tile.y + 2, tile.width - kMenuTextRight - keyWidth, item.label, ink);
      g.TextFit(tile.x + 3, tile.y + 13, tile.width - kMenuTextRight, item.detail, ink);
      continue;
    }
    if (item.on) g.Fill(tile, kInk);
    else if (usable)
    {
      g.Dither(tile, kFaint, 2);
      g.Stroke(tile, row == kRows - 1 ? kFaint : kDim);
    }
    else
    {
      g.DottedHLine(tile.x, tile.y, tile.width, kShade);
      g.DottedHLine(tile.x, tile.y + tile.height - 1, tile.width, kShade);
    }
    const Color ink = item.on ? kBlack : usable ? kInk : kFaint;
    int keyWidth = 0;
    if (item.key != nullptr)
    {
      keyWidth = Gfx::Measure(item.key) + 3;
      g.Text(tile.x + tile.width - keyWidth, tile.y + 2, item.key, item.on ? kBlack : usable ? kFn : kShade);
    }
    g.TextFit(tile.x + 3, tile.y + 2, tile.width - kMenuTextRight - keyWidth, item.label, ink);
    g.TextFit(tile.x + 3, tile.y + 13, tile.width - kMenuTextRight, item.detail, item.on ? kBlack : usable ? kDim : kShade);
  }
}

void SceneContent(Gfx& g, const Controller& controller, Animator& animator, Scene scene, std::uint8_t page)
{
  switch (scene)
  {
    case Scene::Instrument: InstrumentScene(g, controller, animator, page); break;
    case Scene::Sequence: SequenceScene(g, controller, animator, page); break;
    case Scene::Tape:
      if (page == kTapeSession) SessionScene(g, controller, animator);
      else if (page == kTapeSong) TapeScene(g, controller, animator);
      else if (page == kTapeMix) MixScene(g, controller, animator);
      else if (page == kTapeSends) SendsScene(g, controller, animator);
      else FxScene(g, controller, animator);
      break;
    case Scene::Setup:
      if (page < kSetupKeys) ProjectScene(g, controller, animator, page);
      else
      {
        // KEYS, CHORD, ARP, SYSTEM: slot pages like INSTR.
        const std::size_t settings = std::min<std::size_t>(page - kSetupKeys, kSettingsPageCount - 1);
        const UiState& state = controller.State();
        DrawSlotPage(g, controller, animator, SettingsPage(settings), state.settingsFocus[settings], page == controller.CurrentPage(),
                     Animator::Key("settings-focus", static_cast<std::uint32_t>(settings)));
      }
      break;
  }
}

}  // namespace groove::render
