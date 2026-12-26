#include "tray/osd_overlay.hpp"
#include "timing/ui_phase_timing.hpp"
#ifdef GTG_FEATURE_OVERLAY
#include "../../overlay/integration/runtime.hpp"
#endif
#include "localization/localization.hpp"
#include "settings/settings.hpp"
#include "logging/logger.hpp"
#include "sysmem/reclaim_win32.hpp"
#include "topapp/alert_rule.hpp"
#include "topapp/marquee.hpp"
#include "tray/osd_animation.hpp"
#include "tray/osd_tiny.hpp"
#include "telemetry/presentation_reading.hpp"

#include <windows.h>
#include <windowsx.h>
#include <gdiplus.h>
#include <dwmapi.h>
#include <objbase.h>
#include <shellapi.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>
#include <limits>
#include <utility>
#include <vector>
#ifdef GTG_FEATURE_CKP
#include <chrono>
#endif

namespace gtg::tray {
namespace {

// GUID_SESSION_DISPLAY_STATUS from the Windows SDK. Keeping the value local
// avoids adding PowrProf solely to provide storage for the GUID constant.
constexpr GUID kSessionDisplayStatusGuid{
    0x2b84c20e, 0xad23, 0x4ddf, {0x93, 0xdb, 0x05, 0xff, 0xbd, 0x7e, 0xfc, 0xa5}};
constexpr DWORD kDisplayOff = 0;
constexpr DWORD kDisplayOn = 1;
constexpr DWORD kDisplayDimmed = 2;

struct ScopedScreenDc {
    HDC value{GetDC(nullptr)};
    ~ScopedScreenDc() { if (value != nullptr) ReleaseDC(nullptr, value); }
};

struct ScopedMemoryDc {
    HDC value{};
    explicit ScopedMemoryDc(HDC compatible) : value(CreateCompatibleDC(compatible)) {}
    ~ScopedMemoryDc() { if (value != nullptr) DeleteDC(value); }
};

struct ScopedBitmap {
    HBITMAP value{};
    ~ScopedBitmap() { if (value != nullptr) DeleteObject(value); }
};

struct ScopedSelection {
    HDC dc;
    HGDIOBJ previous;
    ~ScopedSelection() { if (previous && previous != HGDI_ERROR) SelectObject(dc, previous); }
};

// The surface every layered-window update is drawn into: a top-down 32 bpp
// DIB of the window's size. Null on failure.
HBITMAP CreateLayeredDib(const HDC screen, const int width, const int height,
                         void*& pixels) noexcept {
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = width;
    info.bmiHeader.biHeight = -height;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    pixels = nullptr;
    return CreateDIBSection(screen, &info, DIB_RGB_COLORS, &pixels, nullptr, 0);
}

void AddRoundedRectangle(Gdiplus::GraphicsPath& path, const Gdiplus::RectF& rect,
                         const Gdiplus::REAL radius) {
    const Gdiplus::REAL diameter = radius * 2.0F;
    path.AddArc(rect.X, rect.Y, diameter, diameter, 180.0F, 90.0F);
    path.AddArc(rect.GetRight() - diameter, rect.Y, diameter, diameter, 270.0F, 90.0F);
    path.AddArc(rect.GetRight() - diameter, rect.GetBottom() - diameter,
                diameter, diameter, 0.0F, 90.0F);
    path.AddArc(rect.X, rect.GetBottom() - diameter, diameter, diameter, 90.0F, 90.0F);
    path.CloseFigure();
}

void DrawText(Gdiplus::Graphics& graphics, const std::wstring& text,
              const Gdiplus::RectF& bounds, Gdiplus::Font& font,
              const Gdiplus::Color color, const Gdiplus::StringAlignment alignment) {
    Gdiplus::SolidBrush brush(color);
    Gdiplus::StringFormat format;
    format.SetAlignment(alignment);
    format.SetLineAlignment(Gdiplus::StringAlignmentCenter);
    format.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
    format.SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);
    graphics.DrawString(text.c_str(), -1, &font, bounds, &format, &brush);
}

// Play time, set into the bottom-right corner of a curve (owner design,
// 2026-10-07, design/FPS-game-time-design.png): a translucent plate behind
// the text separates it from the trace it sits on, and the text is a bright
// yellow no record uses, so it reads as its own thing at a glance while the
// number stays the loudest item in the cell. `right` and `bottom` are the
// corner the plate is anchored to.
void DrawPlayTime(Gdiplus::Graphics& graphics, const std::wstring& text,
                  const Gdiplus::REAL right, const Gdiplus::REAL bottom,
                  const Gdiplus::REAL em_px, const Gdiplus::REAL scale) {
    if (text.empty()) return;
    Gdiplus::FontFamily family(L"Segoe UI");
    Gdiplus::Font font(&family, em_px, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
    Gdiplus::StringFormat format(Gdiplus::StringFormat::GenericTypographic());
    format.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap |
                          Gdiplus::StringFormatFlagsMeasureTrailingSpaces);
    Gdiplus::RectF measured{};
    graphics.MeasureString(text.c_str(), -1, &font, Gdiplus::PointF{0.0F, 0.0F},
                           &format, &measured);
    const Gdiplus::REAL pad_x = 2.5F * scale;
    const Gdiplus::REAL pad_y = 0.5F * scale;
    const Gdiplus::RectF plate{right - measured.Width - pad_x * 2.0F,
                               bottom - measured.Height - pad_y * 2.0F,
                               measured.Width + pad_x * 2.0F,
                               measured.Height + pad_y * 2.0F};
    Gdiplus::GraphicsPath plate_path;
    AddRoundedRectangle(plate_path, plate, 2.0F * scale);
    Gdiplus::SolidBrush plate_fill(Gdiplus::Color(150, 70, 82, 92));
    graphics.FillPath(&plate_fill, &plate_path);
    Gdiplus::SolidBrush ink(Gdiplus::Color(255, 255, 214, 64));
    graphics.DrawString(text.c_str(), -1, &font,
                        Gdiplus::PointF{plate.X + pad_x, plate.Y + pad_y}, &format, &ink);
}

// The face of an app name floated over a compact cell's curve. The band is the
// sparkline's, 10 dip tall, and the owner chose the largest face whose ink
// stays inside it over a larger one that would rise past the curve. Mixed
// Latin and CJK ink spans about 1.09 em (ideographs 0.88 above the baseline,
// Latin descenders 0.21 below), so that face is 9 dip: 10 clipped the tops of
// Chinese names.
constexpr float kAlertCellEmDip = 9.0F;
// Over an expanded lane's curve, which is taller: a face a little larger, on
// a plate centred in the curve.
constexpr float kAlertLaneEmDip = 11.0F;
constexpr float kAlertLaneBandDip = 15.0F;

// An app name floated over a curve (owner design, 2026-10-16): right-aligned
// on the newest data, on a dark plate so it reads over the trace, in the
// record's own accent. A name that fits never moves. One that does not
// scrolls on the desktop window and pages in the in-game bitmap, which is
// drawn twice a second and cannot scroll smoothly.
const Gdiplus::Color kAlertPlate(190, 20, 26, 34);

// One face for every floated name, so measuring, drawing and pre-rendering
// the text agree to the pixel.
struct AlertFace {
    Gdiplus::FontFamily family{L"Segoe UI"};
    Gdiplus::Font font;
    Gdiplus::StringFormat format{Gdiplus::StringFormat::GenericTypographic()};

    explicit AlertFace(const Gdiplus::REAL em_px)
        : font(&family, em_px, Gdiplus::FontStyleBold, Gdiplus::UnitPixel) {
        format.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap |
                              Gdiplus::StringFormatFlagsMeasureTrailingSpaces);
    }
};

// Where a floated name goes, and whether it fits.
struct AlertLayout {
    Gdiplus::RectF plate;
    Gdiplus::RectF window;   // the plate less its padding: where text may show
    Gdiplus::REAL text_width{};
    Gdiplus::REAL top{};     // where the line box starts
    bool overflow{};
};

AlertLayout MeasureAlert(Gdiplus::Graphics& graphics, AlertFace& face, const std::wstring& text,
                         const Gdiplus::RectF& band, const Gdiplus::REAL em_px,
                         const Gdiplus::REAL scale) {
    AlertLayout layout;
    Gdiplus::RectF measured{};
    graphics.MeasureString(text.c_str(), -1, &face.font, Gdiplus::PointF{0.0F, 0.0F}, &face.format,
                           &measured);
    layout.text_width = measured.Width;
    const Gdiplus::REAL pad = 2.5F * scale;
    layout.overflow = measured.Width > band.Width - pad * 2.0F;
    const Gdiplus::REAL plate_width = layout.overflow ? band.Width : measured.Width + pad * 2.0F;
    layout.plate = {band.GetRight() - plate_width, band.Y, plate_width, band.Height};
    layout.window = {layout.plate.X + pad, layout.plate.Y, layout.plate.Width - pad * 2.0F,
                     layout.plate.Height};
    // Centred on the ink, not the line box: ideographs stand 0.88 em above the
    // baseline and Latin descenders hang 0.21 below it, so the baseline goes
    // half the difference under the band's middle.
    const Gdiplus::REAL ascent =
        em_px * static_cast<Gdiplus::REAL>(face.family.GetCellAscent(Gdiplus::FontStyleBold)) /
        static_cast<Gdiplus::REAL>(face.family.GetEmHeight(Gdiplus::FontStyleBold));
    layout.top = band.Y + band.Height / 2.0F + (0.88F - 0.21F) / 2.0F * em_px - ascent;
    return layout;
}

void DrawAlertPlate(Gdiplus::Graphics& graphics, const AlertLayout& layout,
                    const Gdiplus::REAL scale) {
    Gdiplus::GraphicsPath path;
    AddRoundedRectangle(path, layout.plate, 2.0F * scale);
    Gdiplus::SolidBrush fill(kAlertPlate);
    graphics.FillPath(&fill, &path);
}

// How far a moving name has travelled, `elapsed_ms` after it appeared.
Gdiplus::REAL AlertOffset(const AlertLayout& layout, const Gdiplus::REAL scale,
                          const std::uint64_t elapsed_ms, const bool paged) {
    if (!layout.overflow) return 0.0F;
    return paged ? topapp::marquee::PageOffset(elapsed_ms, layout.text_width, layout.window.Width,
                                               topapp::marquee::kPageMs)
                 : topapp::marquee::ScrollOffset(elapsed_ms, layout.text_width, layout.window.Width,
                                                 topapp::marquee::kGapDip * scale,
                                                 topapp::marquee::kSpeedDipPerSecond * scale,
                                                 topapp::marquee::kPauseMs);
}

// The text fades into the plate at both edges of a scrolling name instead of
// being cut.
void DrawAlertFades(Gdiplus::Graphics& graphics, const Gdiplus::RectF& window,
                    const Gdiplus::REAL scale) {
    const Gdiplus::REAL fade = 4.0F * scale;
    const Gdiplus::Color clear(0, kAlertPlate.GetR(), kAlertPlate.GetG(), kAlertPlate.GetB());
    Gdiplus::LinearGradientBrush left(Gdiplus::PointF{window.X - 0.5F, 0.0F},
                                      Gdiplus::PointF{window.X + fade, 0.0F}, kAlertPlate, clear);
    graphics.FillRectangle(&left, window.X, window.Y, fade, window.Height);
    Gdiplus::LinearGradientBrush right(Gdiplus::PointF{window.GetRight() - fade, 0.0F},
                                       Gdiplus::PointF{window.GetRight() + 0.5F, 0.0F}, clear,
                                       kAlertPlate);
    graphics.FillRectangle(&right, window.GetRight() - fade, window.Y, fade, window.Height);
}

// A floated name drawn in one go: plate and text, paged when it overflows.
// The in-game bitmap and any other still picture use this.
void DrawAlertLabel(Gdiplus::Graphics& graphics, const std::wstring& text,
                    const Gdiplus::RectF& band, const Gdiplus::REAL em_px,
                    const Gdiplus::REAL scale, const std::uint32_t argb,
                    const std::uint64_t elapsed_ms) {
    if (text.empty() || band.Width <= 0.0F || band.Height <= 0.0F) return;
    AlertFace face(em_px);
    const AlertLayout layout = MeasureAlert(graphics, face, text, band, em_px, scale);
    DrawAlertPlate(graphics, layout, scale);
    Gdiplus::Region previous_clip;
    graphics.GetClip(&previous_clip);
    graphics.SetClip(layout.window, Gdiplus::CombineModeIntersect);
    Gdiplus::SolidBrush ink{Gdiplus::Color(static_cast<Gdiplus::ARGB>(argb))};
    graphics.DrawString(
        text.c_str(), -1, &face.font,
        Gdiplus::PointF{layout.window.X - AlertOffset(layout, scale, elapsed_ms, true), layout.top},
        &face.format, &ink);
    graphics.SetClip(&previous_clip);
}

// The text of a moving name, drawn once and alone into a strip as tall as its
// window: premultiplied BGRA, x 0 at the text's origin, y 0 at the window's
// top. Empty on failure, which leaves the name static.
std::vector<std::uint8_t> RenderAlertStrip(AlertFace& face, const std::wstring& text,
                                           const AlertLayout& layout, const std::uint32_t argb,
                                           int& width, int& height) {
    width = static_cast<int>(std::ceil(layout.text_width)) + 2;
    height = static_cast<int>(std::ceil(layout.window.Height));
    std::vector<std::uint8_t> pixels;
    if (width <= 0 || height <= 0) return pixels;
    pixels.assign(static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4, 0);
    Gdiplus::Bitmap strip(width, height, width * 4, PixelFormat32bppPARGB, pixels.data());
    Gdiplus::Graphics graphics(&strip);
    if (strip.GetLastStatus() != Gdiplus::Ok || graphics.GetLastStatus() != Gdiplus::Ok) {
        pixels.clear();
        return pixels;
    }
    graphics.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);
    Gdiplus::SolidBrush ink{Gdiplus::Color(static_cast<Gdiplus::ARGB>(argb))};
    graphics.DrawString(text.c_str(), -1, &face.font,
                        Gdiplus::PointF{0.0F, layout.top - layout.window.Y}, &face.format, &ink);
    graphics.Flush(Gdiplus::FlushIntentionSync);
    return pixels;
}

// A moving name's text where it is `elapsed_ms` after it appeared: the strip
// twice, a cycle apart, so the loop is seamless; then the fades. Whole-pixel
// positions, so the strip is copied rather than resampled.
void DrawMovingText(Gdiplus::Graphics& graphics, std::vector<std::uint8_t>& pixels, const int width,
                    const int height, const Gdiplus::RectF& window, const Gdiplus::REAL text_width,
                    const Gdiplus::REAL scale, const std::uint64_t elapsed_ms) {
    if (pixels.empty()) return;
    AlertLayout layout;
    layout.window = window;
    layout.text_width = text_width;
    layout.overflow = true;
    const Gdiplus::REAL offset = AlertOffset(layout, scale, elapsed_ms, false);
    Gdiplus::Bitmap strip(width, height, width * 4, PixelFormat32bppPARGB, pixels.data());
    if (strip.GetLastStatus() != Gdiplus::Ok) return;
    Gdiplus::Region previous_clip;
    graphics.GetClip(&previous_clip);
    graphics.SetClip(window, Gdiplus::CombineModeIntersect);
    // A copy, not a resample: the default filter blurs even at whole pixels.
    const auto interpolation = graphics.GetInterpolationMode();
    const auto pixel_offset = graphics.GetPixelOffsetMode();
    graphics.SetInterpolationMode(Gdiplus::InterpolationModeNearestNeighbor);
    graphics.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
    const INT y = static_cast<INT>(std::floor(window.Y));
    for (const Gdiplus::REAL start :
         {window.X - offset, window.X - offset + text_width + topapp::marquee::kGapDip * scale}) {
        const INT x = static_cast<INT>(std::floor(start));
        graphics.DrawImage(&strip, Gdiplus::Rect{x, y, width, height}, 0, 0, width, height,
                           Gdiplus::UnitPixel);
    }
    graphics.SetInterpolationMode(interpolation);
    graphics.SetPixelOffsetMode(pixel_offset);
    DrawAlertFades(graphics, window, scale);
    graphics.SetClip(&previous_clip);
}

// Which top-app record a metric is, if it is one.
std::optional<topapp::Record> AlertRecord(const compact::Metric metric) noexcept {
    switch (metric) {
        case compact::Metric::Gpu:
            return topapp::Record::Gpu;
        case compact::Metric::Vram:
            return topapp::Record::Vram;
        case compact::Metric::Cpu:
            return topapp::Record::Cpu;
        case compact::Metric::Ram:
            return topapp::Record::Ram;
        default:
            return std::nullopt;
    }
}

// The record a Details column is drawn as, for its accent.
compact::Metric MetricOf(const topapp::Column column) noexcept {
    switch (column) {
        case topapp::Column::Gpu:
            return compact::Metric::Gpu;
        case topapp::Column::Vram:
            return compact::Metric::Vram;
        case topapp::Column::Cpu:
            return compact::Metric::Cpu;
        case topapp::Column::Ram:
            return compact::Metric::Ram;
        case topapp::Column::Network:
            return compact::Metric::Network;
    }
    return compact::Metric::Gpu;
}

// One line drawn in pieces, so a piece can differ in colour.
//
// Typographic format throughout, because the default StringFormat pads every
// run by roughly a sixth of an em on each side. That is invisible when a line
// is drawn once and accumulates into a visible gap when the same line is
// drawn in five pieces.
struct TextRun {
    std::wstring text;
    Gdiplus::Color color;
};

void DrawRuns(Gdiplus::Graphics& graphics, const std::vector<TextRun>& runs,
              const Gdiplus::RectF& bounds, Gdiplus::Font& font,
              const Gdiplus::StringAlignment alignment) {
    Gdiplus::StringFormat format(Gdiplus::StringFormat::GenericTypographic());
    format.SetFormatFlags(format.GetFormatFlags() |
                          Gdiplus::StringFormatFlagsNoWrap |
                          Gdiplus::StringFormatFlagsMeasureTrailingSpaces);
    std::vector<float> widths;
    widths.reserve(runs.size());
    float total = 0.0F;
    float height = 0.0F;
    for (const auto& run : runs) {
        Gdiplus::RectF measured;
        graphics.MeasureString(run.text.c_str(), -1, &font,
                               Gdiplus::PointF(0.0F, 0.0F), &format, &measured);
        widths.push_back(measured.Width);
        total += measured.Width;
        if (measured.Height > height) height = measured.Height;
    }
    float cursor = bounds.X;
    if (alignment == Gdiplus::StringAlignmentFar) {
        cursor = bounds.GetRight() - total;
    } else if (alignment == Gdiplus::StringAlignmentCenter) {
        cursor = bounds.X + (bounds.Width - total) / 2.0F;
    }
    // Centred the way DrawText centres its single run, so a line that gains
    // pieces does not shift on its row.
    const float top = bounds.Y + (bounds.Height - height) / 2.0F;
    for (std::size_t i = 0; i < runs.size(); ++i) {
        Gdiplus::SolidBrush brush(runs[i].color);
        graphics.DrawString(runs[i].text.c_str(), -1, &font,
                            Gdiplus::PointF(cursor, top), &format, &brush);
        cursor += widths[i];
    }
}

Gdiplus::Color VisualColor(const OsdVisual visual) {
    switch (visual) {
    case OsdVisual::Armed: return {255, 70, 210, 137};
    case OsdVisual::Warning: return {255, 255, 184, 72};
    case OsdVisual::Protected: return {255, 75, 174, 255};
    case OsdVisual::Fault: return {255, 255, 82, 92};
    case OsdVisual::Neutral: return {255, 170, 181, 198};
    }
    return {255, 170, 181, 198};
}

std::wstring FormatMetric(const std::optional<double> value, const wchar_t* suffix,
                          const int precision = 0) {
    if (!value) return L"—";
    return precision == 0 ? std::format(L"{:.0f}{}", *value, suffix)
                          : std::format(L"{:.1f}{}", *value, suffix);
}

using MetricMember = std::optional<double> telemetry::Sample::*;

// One accent per record, named once. These eighteen literals used to be
// repeated across the compact cells, the narrow two-column fallback and the
// expanded lanes, so a record could be recoloured in one view and not the
// others. Accent() is the only place that maps a record to its colour.
const Gdiplus::Color kAccentTemperature(255, 255, 91, 94);
const Gdiplus::Color kAccentPower(255, 77, 160, 255);
const Gdiplus::Color kAccentVram(255, 255, 173, 69);
const Gdiplus::Color kAccentGpu(255, 75, 214, 139);
const Gdiplus::Color kAccentCpu(255, 183, 121, 255);
const Gdiplus::Color kAccentRam(255, 255, 122, 196);
const Gdiplus::Color kAccentFps(255, 92, 220, 215);
// Hosts: sand, a warm neutral no record owns. Silver was compared on the
// prototype boards and read as FPS's white alarm in Tiny.
const Gdiplus::Color kAccentHosts(255, 230, 204, 150);
// Virtual commit rides behind RAM and is deliberately not a record of its own:
// it has no cell, no lane and no slot in the arrangement.
const Gdiplus::Color kAccentCommit(255, 228, 196, 76);
// Network is one record with one accent, like every other. Receive carries it;
// transmit is drawn in a neutral that claims to be nobody -- the same shape as
// commit riding behind RAM, and for the same reason: a second hue here would
// read as a second record.
//
// Lime is the one clear gap in the palette. The seven accents sit at roughly
// 359, 213, 35, 150, 271, 328 and 178 degrees; 75 collides with none of them.
const Gdiplus::Color kAccentNetwork(255, 200, 232, 92);
// Bright enough to be told apart from lime where the two cross, and cool
// enough not to be mistaken for a second lime. Against the main window's
// near-white chart this same role needs a much darker colour; see
// `net_sent_color` in history_chart.cpp.
const Gdiplus::Color kNetworkSent(255, 122, 186, 255);
// The colour every record draws its reading in, and the tint a direction
// mark takes beside it: near enough the record accent to belong to it, far
// enough from the white to sit behind the number rather than beside it.
const Gdiplus::Color kValuePrimary(255, 245, 248, 252);
const Gdiplus::Color kNetworkMark(235, 200, 232, 92);

// The figure the reader sees after a reclaim. GiB rather than a percentage,
// deliberately: the cell already shows a percentage, and a delta in the same
// unit would be read as the reading itself.
std::wstring FormatReclaimResult(const sysmem::reclaim::Outcome& outcome) {
    switch (sysmem::reclaim::ToneOf(outcome)) {
        case sysmem::reclaim::ResultTone::Gain: {
            const double gib = sysmem::reclaim::FreedGib(outcome);
            return std::format(L"+{:.{}f} GB", gib,
                               sysmem::reclaim::FreedDecimals(gib));
        }
        case sysmem::reclaim::ResultTone::Loss: {
            const double gib = sysmem::reclaim::FreedGib(outcome);
            return std::format(L"{:.{}f} GB", gib,
                               sysmem::reclaim::FreedDecimals(gib));
        }
        case sysmem::reclaim::ResultTone::Neutral:
            break;
    }
    // Something was done, but the machine moved less than the noise floor.
    // Saying "+0.0 GB" would claim more than is known.
    return L"--";
}

std::uint32_t ReclaimResultTint(const sysmem::reclaim::Outcome& outcome) noexcept {
    // Green already means healthy in this palette, so a gain borrows it
    // instead of introducing a colour the reader has to learn.
    switch (sysmem::reclaim::ToneOf(outcome)) {
        case sysmem::reclaim::ResultTone::Gain:   return 0xFF4BD68BU;
        case sysmem::reclaim::ResultTone::Loss:   return 0xFFFF5B5EU;
        case sysmem::reclaim::ResultTone::Neutral: break;
    }
    return 0xB4CDD6E2U;
}

// What became of the process Details was asked to end, in the indicator over
// the control. A refusal says why, since the reader asked for something and
// is owed the reason it was not done.
std::wstring EndResultText(const endtask::Report& report) {
    using endtask::Outcome;
    using endtask::Refusal;
    switch (report.outcome) {
        case Outcome::Closed:
            return std::wstring(localization::Select(L"已關閉", L"Closed"));
        case Outcome::Ended:
            return std::wstring(localization::Select(L"已強制結束", L"Ended"));
        case Outcome::StillOpen:
            return std::wstring(localization::Select(L"仍開著", L"Still open"));
        case Outcome::Gone:
            return std::wstring(localization::Select(L"已不存在", L"Already gone"));
        case Outcome::Refused:
            switch (report.refusal) {
                case Refusal::Gtg:
                    return std::wstring(localization::Select(L"GTG 不結束自己", L"GTG itself"));
                case Refusal::Critical:
                    return std::wstring(localization::Select(L"系統必要程序", L"Critical"));
                case Refusal::NoImage:
                    return std::wstring(localization::Select(L"系統核心程序", L"Kernel process"));
                case Refusal::Shell:
                    return std::wstring(localization::Select(L"桌面殼層", L"Desktop shell"));
                case Refusal::None:
                    break;
            }
            break;
        case Outcome::Denied:
            return std::wstring(localization::Select(L"拒絕存取", L"Access denied"));
        case Outcome::Stuck:
            return std::wstring(localization::Select(L"卡在系統中", L"Stuck"));
        case Outcome::Abandoned:
        case Outcome::Failed:
            break;
    }
    return std::wstring(localization::Select(L"無法執行", L"Could not run"));
}

// Green for gone as asked, the neutral ink for gone before anything was done,
// amber for an app still there by its own choice or held by the system, red
// where nothing could be done.
std::uint32_t EndResultTint(const endtask::Report& report) noexcept {
    switch (report.outcome) {
        case endtask::Outcome::Closed:
        case endtask::Outcome::Ended:
            return 0xFF4BD68BU;
        case endtask::Outcome::Gone:
            return 0xB4CDD6E2U;
        case endtask::Outcome::StillOpen:
        case endtask::Outcome::Stuck:
            return 0xFFFFB848U;
        default:
            break;
    }
    return 0xFFFF5B5EU;
}

Gdiplus::Color Accent(const compact::Metric metric) noexcept {
    switch (metric) {
        case compact::Metric::Temperature: return kAccentTemperature;
        case compact::Metric::Power: return kAccentPower;
        case compact::Metric::Vram: return kAccentVram;
        case compact::Metric::Gpu: return kAccentGpu;
        case compact::Metric::Cpu: return kAccentCpu;
        case compact::Metric::Ram: return kAccentRam;
        case compact::Metric::Fps: return kAccentFps;
        case compact::Metric::Network: return kAccentNetwork;
        case compact::Metric::Hosts:
            return kAccentHosts;
    }
    return kAccentTemperature;
}

void DrawCompactSparkline(Gdiplus::Graphics& graphics,
                          const std::deque<telemetry::Sample>& samples,
                          std::uint64_t start, std::uint64_t end,
                          MetricMember member, const Gdiplus::RectF& bounds,
                          Gdiplus::Color color, double minimum_span, float scale) {
    // Traverse only the visible tail, never the entire one-hour history.
    std::vector<std::pair<std::uint64_t, double>> values;
    double low = std::numeric_limits<double>::max();
    double high = std::numeric_limits<double>::lowest();
    for (auto it = samples.rbegin(); it != samples.rend(); ++it) {
        if (it->monotonic_ms < start) break;
        const auto value = (*it).*member;
        if (it->monotonic_ms > end || !value || !std::isfinite(*value)) continue;
        values.emplace_back(it->monotonic_ms, *value);
        low = std::min(low, *value);
        high = std::max(high, *value);
    }
    if (values.empty()) return;
    const auto [bottom, top] = compact::SparkRange(low, high, minimum_span);
    const double duration = static_cast<double>(std::max<std::uint64_t>(1, end - start));
    std::vector<Gdiplus::PointF> points;
    points.reserve(values.size());
    for (auto it = values.rbegin(); it != values.rend(); ++it) {
        points.emplace_back(bounds.X + static_cast<float>((it->first - start) / duration) * bounds.Width,
            bounds.GetBottom() - static_cast<float>((it->second - bottom) / (top - bottom)) * bounds.Height);
    }
    Gdiplus::SolidBrush fill(Gdiplus::Color(40, color.GetR(), color.GetG(), color.GetB()));
    Gdiplus::Pen pen(color, 1.0F * scale);
    pen.SetLineJoin(Gdiplus::LineJoinRound);
    if (points.size() == 1) {
        graphics.FillEllipse(&fill, points.front().X - scale, points.front().Y - scale, 2 * scale, 2 * scale);
        return;
    }
    Gdiplus::GraphicsPath area;
    area.AddLines(points.data(), static_cast<INT>(points.size()));
    area.AddLine(points.back(), {points.back().X, bounds.GetBottom()});
    area.AddLine(Gdiplus::PointF(points.back().X, bounds.GetBottom()),
                 Gdiplus::PointF(points.front().X, bounds.GetBottom()));
    area.CloseFigure();
    graphics.FillPath(&fill, &area);
    // Same solid interpolation convention as full charts; darker intervals are
    // inferred, not measured. Avoid extra tick marks/labels in this tiny view.
    Gdiplus::SolidBrush gap_fill(Gdiplus::Color(110, 8, 19, 31));
    for (std::size_t i = 1; i < points.size(); ++i) {
        const auto newer = values[values.size() - 1 - i].first;
        const auto older = values[values.size() - i].first;
        if (newer - older > telemetry::kPresentationGapMs) {
            graphics.FillRectangle(&gap_fill, points[i - 1].X, bounds.Y,
                std::max(scale, points[i].X - points[i - 1].X), bounds.Height);
        }
    }
    graphics.DrawLines(&pen, points.data(), static_cast<INT>(points.size()));
}

// Two overlaid series on a shared 0-100 % scale: Virtual Commit first, then
// physical RAM, so RAM always reads as the subject. Unavailable readings break
// the stroke rather than dropping to a fabricated 0 %.
// Both directions of a network record, on one axis.
//
// The shared span is the point. Scaled independently, 12 MB/s of receive and
// 800 B/s of send would be drawn the same height, and the cell would be
// telling its reader the opposite of what is happening. `peak` is the largest
// rate in either direction across the window, so the quieter direction is
// drawn quiet.
//
// Each curve is a line over a translucent area down to the baseline, which is
// the shape every other sparkline here already uses -- the two differ by
// colour and by the receive curve being drawn last, so it stays legible where
// they cross.
void DrawNetworkSparkline(Gdiplus::Graphics& graphics,
                          const std::deque<net::HistorySample>& samples,
                          const std::uint64_t start, const std::uint64_t end,
                          const Gdiplus::RectF& bounds, const double peak,
                          const Gdiplus::Color received_color,
                          const Gdiplus::Color sent_color, const float scale) {
    const double duration = static_cast<double>(std::max<std::uint64_t>(1, end - start));
    // A flat pair of curves on an idle link is correct; dividing by it is not.
    const double span = peak > 0.0 ? peak : 1.0;

    const auto stroke = [&](const bool sent, const Gdiplus::Color color) {
        std::vector<Gdiplus::PointF> points;
        for (const auto& sample : samples) {
            if (sample.monotonic_ms < start || sample.monotonic_ms > end) continue;
            const auto& value = sent ? sample.sent_bytes_per_second
                                     : sample.received_bytes_per_second;
            // A refused reading leaves a hole rather than a line drawn across
            // it. The link stopped reporting; joining the ends would invent
            // the traffic that was never measured.
            if (!value) {
                if (points.size() >= 2) {
                    Gdiplus::GraphicsPath area;
                    area.AddLines(points.data(), static_cast<INT>(points.size()));
                    area.AddLine(points.back(),
                                 {points.back().X, bounds.GetBottom()});
                    area.AddLine(Gdiplus::PointF(points.back().X, bounds.GetBottom()),
                                 Gdiplus::PointF(points.front().X, bounds.GetBottom()));
                    area.CloseFigure();
                    Gdiplus::SolidBrush fill(Gdiplus::Color(
                        40, color.GetR(), color.GetG(), color.GetB()));
                    graphics.FillPath(&fill, &area);
                    Gdiplus::Pen line(color, std::max(1.0F, 1.0F * scale));
                    line.SetLineJoin(Gdiplus::LineJoinRound);
                    graphics.DrawLines(&line, points.data(),
                                       static_cast<INT>(points.size()));
                }
                points.clear();
                continue;
            }
            const double height = static_cast<double>(*value) / span;
            points.emplace_back(
                bounds.X + static_cast<float>((sample.monotonic_ms - start) / duration) *
                               bounds.Width,
                bounds.GetBottom() -
                    static_cast<float>(std::clamp(height, 0.0, 1.0)) * bounds.Height);
        }
        if (points.size() < 2) return;
        Gdiplus::GraphicsPath area;
        area.AddLines(points.data(), static_cast<INT>(points.size()));
        area.AddLine(points.back(), {points.back().X, bounds.GetBottom()});
        area.AddLine(Gdiplus::PointF(points.back().X, bounds.GetBottom()),
                     Gdiplus::PointF(points.front().X, bounds.GetBottom()));
        area.CloseFigure();
        Gdiplus::SolidBrush fill(Gdiplus::Color(
            40, color.GetR(), color.GetG(), color.GetB()));
        graphics.FillPath(&fill, &area);
        Gdiplus::Pen line(color, std::max(1.0F, 1.0F * scale));
        line.SetLineJoin(Gdiplus::LineJoinRound);
        graphics.DrawLines(&line, points.data(), static_cast<INT>(points.size()));
    };

    // Sent first, so received is on top where they overlap: it is the larger
    // of the two almost always, and the one the reader is looking for.
    stroke(true, sent_color);
    stroke(false, received_color);
}

void DrawMemorySparkline(Gdiplus::Graphics& graphics,
                         const std::deque<sysmem::HistorySample>& samples,
                         const std::uint64_t start, const std::uint64_t end,
                         const Gdiplus::RectF& bounds,
                         const Gdiplus::Color physical_color,
                         const Gdiplus::Color commit_color, const float scale) {
    const double duration = static_cast<double>(std::max<std::uint64_t>(1, end - start));
    const auto x_for = [&](const std::uint64_t timestamp) {
        return bounds.X +
               static_cast<float>((timestamp - start) / duration) * bounds.Width;
    };

    // A history younger than the window leaves a real absence at the left. Mark
    // it the way FPS does, so it reads as "not observed yet" rather than as a
    // broken curve. The first sample is never dragged to the edge: that would
    // draw a value nobody measured.
    std::optional<std::uint64_t> first_visible;
    for (const auto& sample : samples) {
        if (sample.monotonic_ms < start || sample.monotonic_ms > end) continue;
        if (!sample.physical_percent && !sample.commit_percent) continue;
        first_visible = sample.monotonic_ms;
        break;
    }
    const float data_left = first_visible ? x_for(*first_visible) : bounds.GetRight();
    if (data_left > bounds.X + 1.0F) {
        Gdiplus::Pen no_data(
            Gdiplus::Color(120, physical_color.GetR(), physical_color.GetG(),
                           physical_color.GetB()),
            std::max(1.0F, 0.8F * scale));
        no_data.SetDashStyle(Gdiplus::DashStyleDot);
        const float y = bounds.Y + bounds.Height / 2.0F;
        graphics.DrawLine(&no_data, bounds.X, y, data_left, y);
    }

    const auto stroke = [&](const bool commit, const Gdiplus::Color color,
                            const float width) {
        Gdiplus::Pen line(color, std::max(1.0F, width * scale));
        line.SetLineJoin(Gdiplus::LineJoinRound);
        std::vector<Gdiplus::PointF> points;
        const auto flush = [&] {
            if (points.size() >= 2)
                graphics.DrawLines(&line, points.data(),
                                   static_cast<INT>(points.size()));
            points.clear();
        };
        for (const auto& sample : samples) {
            if (sample.monotonic_ms < start || sample.monotonic_ms > end) continue;
            const auto value = commit ? sample.commit_percent
                                      : sample.physical_percent;
            if (!value) {
                flush();
                continue;
            }
            const float fraction = std::clamp(*value / 100.0F, 0.0F, 1.0F);
            points.push_back({x_for(sample.monotonic_ms),
                              bounds.GetBottom() - fraction * bounds.Height});
        }
        flush();
    };
    stroke(true, commit_color, 0.8F);
    stroke(false, physical_color, 1.0F);
}

void DrawFpsSparkline(Gdiplus::Graphics& graphics,
                      const std::deque<fps::HistorySample>& samples,
                      const std::uint64_t start, const std::uint64_t end,
                      const Gdiplus::RectF& bounds,
                      const Gdiplus::Color color, const float scale) {
    double maximum = 60.0;
    for (auto it = samples.rbegin(); it != samples.rend(); ++it) {
        if (it->monotonic_ms < start) break;
        if (it->monotonic_ms <= end && it->displayed_fps)
            maximum = std::max(maximum, *it->displayed_fps * 1.1);
    }
    Gdiplus::Pen no_data(Gdiplus::Color(145, color.GetR(), color.GetG(), color.GetB()),
                         std::max(1.0F, 0.8F * scale));
    no_data.SetDashStyle(Gdiplus::DashStyleDot);
    graphics.DrawLine(&no_data, bounds.X, bounds.GetBottom(),
                      bounds.GetRight(), bounds.GetBottom());

    const double duration = static_cast<double>(std::max<std::uint64_t>(1, end - start));
    const auto point_for = [&](const fps::HistorySample& sample) {
        const float x = bounds.X +
            static_cast<float>((sample.monotonic_ms - start) / duration) * bounds.Width;
        const float fraction = static_cast<float>(*sample.displayed_fps / maximum);
        return Gdiplus::PointF(x, bounds.GetBottom() - fraction * bounds.Height);
    };
    Gdiplus::Pen line(color, std::max(1.0F, scale));
    line.SetLineJoin(Gdiplus::LineJoinRound);
    std::vector<Gdiplus::PointF> points;
    const fps::HistorySample* last_valid = nullptr;
    const fps::HistorySample* last_sample = nullptr;
    const fps::HistorySample* first_sample = nullptr;
    const fps::HistorySample* before = nullptr;  // the last one left of `start`
    const fps::HistorySample* after = nullptr;   // the first one right of `end`
    for (const auto& sample : samples) {
        if (sample.monotonic_ms < start) {
            before = &sample;
            continue;
        }
        if (sample.monotonic_ms > end) {
            if (after == nullptr) after = &sample;
            continue;
        }
        if (first_sample == nullptr) first_sample = &sample;
        last_sample = &sample;
        if (sample.displayed_fps) {
            points.push_back(point_for(sample));
            last_valid = &sample;
        }
    }
    // Both ends meet the lane's edges (owner, 2026-10-08: the FPS area slid
    // left and right). The history is recorded about every 600 ms on the UI
    // timer, but the axis is set by the telemetry clock, so the first sample
    // after `start` and the last before `end` sat up to one interval inside
    // the lane -- a different distance on every render, up to ~10 px each
    // side. Interpolate across each edge from the samples either side of it;
    // with nothing newer, hold a fresh reading to `end`. A gap stays a gap:
    // an edge is only drawn to where the curve is already valid.
    const auto y_between = [&](const fps::HistorySample& a, const fps::HistorySample& b,
                               const std::uint64_t at) {
        const float ya = point_for(a).Y;
        const float yb = point_for(b).Y;
        const double span = static_cast<double>(b.monotonic_ms - a.monotonic_ms);
        const float t = span <= 0.0 ? 1.0F
            : static_cast<float>(static_cast<double>(at - a.monotonic_ms) / span);
        return ya + (yb - ya) * t;
    };
    if (!points.empty() && first_sample != nullptr && first_sample->displayed_fps &&
        before != nullptr && before->displayed_fps) {
        points.insert(points.begin(),
                      Gdiplus::PointF(bounds.X, y_between(*before, *first_sample, start)));
    }
    constexpr std::uint64_t kHoldFreshMs = 1'000;
    if (!points.empty() && last_valid != nullptr && last_sample == last_valid) {
        if (after != nullptr && after->displayed_fps) {
            points.emplace_back(bounds.GetRight(), y_between(*last_valid, *after, end));
        } else if (after == nullptr && end - last_valid->monotonic_ms <= kHoldFreshMs) {
            points.emplace_back(bounds.GetRight(), point_for(*last_valid).Y);
        }
    }
    if (last_valid != nullptr && last_sample != nullptr &&
        !last_sample->displayed_fps &&
        last_sample->monotonic_ms > last_valid->monotonic_ms) {
        const float x = bounds.X +
            static_cast<float>((last_sample->monotonic_ms - start) / duration) * bounds.Width;
        points.emplace_back(x, point_for(*last_valid).Y);
    }
    if (points.size() >= 2) {
        Gdiplus::GraphicsPath area;
        area.AddLines(points.data(), static_cast<INT>(points.size()));
        area.AddLine(points.back(), {points.back().X, bounds.GetBottom()});
        area.AddLine(Gdiplus::PointF(points.back().X, bounds.GetBottom()),
                     Gdiplus::PointF(points.front().X, bounds.GetBottom()));
        area.CloseFigure();
        Gdiplus::SolidBrush fill(Gdiplus::Color(40, color.GetR(),
                                     color.GetG(), color.GetB()));
        graphics.FillPath(&fill, &area);
        graphics.DrawLines(&line, points.data(), static_cast<INT>(points.size()));
    } else if (points.size() == 1) {
        Gdiplus::SolidBrush dot(color);
        graphics.FillEllipse(&dot, points.front().X - scale,
                             points.front().Y - scale, 2 * scale, 2 * scale);
    }
    Gdiplus::SolidBrush gap_fill(Gdiplus::Color(95, 8, 19, 31));
    Gdiplus::Pen delayed(Gdiplus::Color(230,
        static_cast<BYTE>(color.GetR() * 0.45F),
        static_cast<BYTE>(color.GetG() * 0.55F),
        static_cast<BYTE>(color.GetB() * 0.55F)),
        std::max(1.0F, 0.9F * scale));
    fps::ForEachHistoryStroke(samples, start, end,
        [&](const fps::HistorySample& from, const fps::HistorySample& to,
            const bool dim) {
            if (!dim) return;
            const auto a = point_for(from);
            const float x = bounds.X +
                static_cast<float>((to.monotonic_ms - start) / duration) * bounds.Width;
            const Gdiplus::PointF b(x, to.displayed_fps ? point_for(to).Y : a.Y);
            Gdiplus::GraphicsPath area;
            area.AddLine(a, b);
            area.AddLine(b, {b.X, bounds.GetBottom()});
            area.AddLine(Gdiplus::PointF(b.X, bounds.GetBottom()),
                         Gdiplus::PointF(a.X, bounds.GetBottom()));
            area.CloseFigure();
            graphics.FillPath(&gap_fill, &area);
            graphics.DrawLine(&delayed, a, b);
        });
}

// The highest reading of `member` in the visible window, for the lanes' and
// the cards' "max". Nothing when there was no reading at all.
std::optional<double> MaximumWithin(const std::deque<telemetry::Sample>& samples,
                                    const std::uint64_t start, const std::uint64_t end,
                                    const MetricMember member) {
    std::optional<double> maximum;
    for (const auto& sample : samples) {
        if (sample.monotonic_ms < start || sample.monotonic_ms > end) continue;
        const auto& value = sample.*member;
        if (value && (!maximum || *value > *maximum)) maximum = value;
    }
    return maximum;
}

// A record's curve over the visible window, on a fixed axis: the lane's and
// the card's alike, so the two views cannot draw one reading two ways.
// `scale` weighs the strokes. Every gap is bridged; `annotate_gaps` also marks
// them along the bottom.
void DrawMetricCurve(Gdiplus::Graphics& graphics, const std::deque<telemetry::Sample>& samples,
                     const std::uint64_t visible_start, const std::uint64_t visible_end,
                     const Gdiplus::RectF& graph, const Gdiplus::Color color, const double minimum,
                     const double maximum, const MetricMember member,
                     const std::vector<telemetry::PresentationGap>& gaps, const bool annotate_gaps,
                     const std::optional<double> threshold, const float scale) {
    Gdiplus::Pen grid(Gdiplus::Color(24, 215, 224, 237), 1.0F * scale);
    graphics.DrawLine(&grid, graph.X, graph.Y + graph.Height / 2.0F,
                      graph.GetRight(), graph.Y + graph.Height / 2.0F);

    const auto y_for = [&](const double value) {
        const double fraction = std::clamp((value - minimum) / (maximum - minimum), 0.0, 1.0);
        return graph.GetBottom() - static_cast<Gdiplus::REAL>(fraction) * graph.Height;
    };
    if (threshold) {
        Gdiplus::Pen threshold_pen(Gdiplus::Color(118, color.GetR(), color.GetG(), color.GetB()),
                                   1.0F * scale);
        threshold_pen.SetDashStyle(Gdiplus::DashStyleDash);
        const Gdiplus::REAL y = y_for(*threshold);
        graphics.DrawLine(&threshold_pen, graph.X, y, graph.GetRight(), y);
    }

    const double visible_duration = static_cast<double>(
        std::max<std::uint64_t>(1, visible_end - visible_start));
    for (const auto& gap : gaps) {
        if (!annotate_gaps) break;
        const auto x_for_gap = [&](const std::uint64_t timestamp) {
            const double elapsed = static_cast<double>(timestamp - visible_start);
            return graph.X + static_cast<Gdiplus::REAL>(elapsed / visible_duration) *
                graph.Width;
        };
        const Gdiplus::REAL left = x_for_gap(gap.start_ms);
        const Gdiplus::REAL right = x_for_gap(gap.end_ms);
        // A shared quiet timing strip replaces repeated vertical edges/"!".
        // All five lanes still retain their darker inferred solid bridges.
        Gdiplus::SolidBrush gap_strip(Gdiplus::Color(120, 255, 184, 72));
        graphics.FillRectangle(&gap_strip, left, graph.GetBottom() - 2.0F * scale,
                               std::max(1.0F, right - left), 2.0F * scale);
    }

    std::vector<Gdiplus::PointF> segment;
    std::optional<std::uint64_t> previous_valid_ms;
    std::optional<Gdiplus::PointF> previous_valid_point;
    const auto flush_segment = [&] {
        if (segment.size() < 2) {
            segment.clear();
            return;
        }
        Gdiplus::GraphicsPath fill_path;
        fill_path.AddLines(segment.data(), static_cast<INT>(segment.size()));
        const Gdiplus::PointF bottom_right(segment.back().X, graph.GetBottom());
        const Gdiplus::PointF bottom_left(segment.front().X, graph.GetBottom());
        fill_path.AddLine(segment.back(), bottom_right);
        fill_path.AddLine(bottom_right, bottom_left);
        fill_path.CloseFigure();
        Gdiplus::SolidBrush fill(Gdiplus::Color(72, color.GetR(), color.GetG(), color.GetB()));
        graphics.FillPath(&fill, &fill_path);
        Gdiplus::Pen line(color, 1.35F * scale);
        line.SetLineJoin(Gdiplus::LineJoinRound);
        graphics.DrawLines(&line, segment.data(), static_cast<INT>(segment.size()));
        segment.clear();
    };
    const auto draw_gap_bridge = [&](const Gdiplus::PointF from,
                                     const Gdiplus::PointF to) {
        Gdiplus::GraphicsPath bridge_area;
        bridge_area.AddLine(from, to);
        bridge_area.AddLine(to, Gdiplus::PointF(to.X, graph.GetBottom()));
        bridge_area.AddLine(Gdiplus::PointF(to.X, graph.GetBottom()),
                            Gdiplus::PointF(from.X, graph.GetBottom()));
        bridge_area.CloseFigure();
        const BYTE dark_red = static_cast<BYTE>(color.GetR() * 2U / 5U);
        const BYTE dark_green = static_cast<BYTE>(color.GetG() * 2U / 5U);
        const BYTE dark_blue = static_cast<BYTE>(color.GetB() * 2U / 5U);
        const Gdiplus::REAL top = std::min(from.Y, to.Y);
        Gdiplus::LinearGradientBrush bridge_fill(
            Gdiplus::PointF(0.0F, top),
            Gdiplus::PointF(0.0F, std::max(top + 1.0F, graph.GetBottom())),
            Gdiplus::Color(178, dark_red, dark_green, dark_blue),
            Gdiplus::Color(62, dark_red, dark_green, dark_blue));
        graphics.FillPath(&bridge_fill, &bridge_area);
        Gdiplus::Pen bridge_line(color, 1.35F * scale);
        bridge_line.SetLineJoin(Gdiplus::LineJoinRound);
        graphics.DrawLine(&bridge_line, from, to);
    };

    for (const auto& sample : samples) {
        if (sample.monotonic_ms < visible_start || sample.monotonic_ms > visible_end) continue;
        const auto& value = sample.*member;
        if (!value) continue;
        const double elapsed = static_cast<double>(sample.monotonic_ms - visible_start);
        const double duration = static_cast<double>(std::max<std::uint64_t>(1,
            visible_end - visible_start));
        const Gdiplus::REAL x = graph.X +
            static_cast<Gdiplus::REAL>(elapsed / duration) * graph.Width;
        const Gdiplus::PointF point(x, y_for(*value));
        if (previous_valid_ms &&
            sample.monotonic_ms - *previous_valid_ms >
                telemetry::kPresentationGapMs) {
            flush_segment();
            if (previous_valid_point) draw_gap_bridge(*previous_valid_point, point);
        }
        segment.push_back(point);
        previous_valid_ms = sample.monotonic_ms;
        previous_valid_point = point;
    }
    flush_segment();
}

// `opacity` is the reader's background opacity, in percent.
void DrawMetricLane(Gdiplus::Graphics& graphics,
                    const int opacity,
                    const std::deque<telemetry::Sample>& samples,
                    const std::uint64_t visible_start,
                    const std::uint64_t visible_end,
                    const Gdiplus::RectF& row,
                    const std::wstring& label,
                    const std::wstring& current,
                    const Gdiplus::Color color,
                    const double minimum,
                    const double maximum,
                    const MetricMember member,
                    Gdiplus::Font& label_font,
                    Gdiplus::Font& value_font,
                    const std::vector<telemetry::PresentationGap>& gaps,
                    const bool annotate_gaps,
                    const std::optional<double> threshold = std::nullopt,
                    const std::wstring_view annotation = {},
                    const bool stale = false) {
    const Gdiplus::REAL scale = compact::LaneScale(row.Height);
    Gdiplus::SolidBrush plate(
        Gdiplus::Color(compact::BackgroundAlpha(12, opacity), 255, 255, 255));
    graphics.FillRectangle(&plate, row);
    Gdiplus::Pen separator(Gdiplus::Color(28, 190, 205, 224), 1.0F * scale);
    graphics.DrawLine(&separator, row.X, row.GetBottom(), row.GetRight(), row.GetBottom());

    // 84, not 70: "VRAM %" overran a 70 dip box and ellipsized to "VRA...".
    const auto label_span = compact::LaneLabelSpan(row.X, scale);
    const auto graph_span = compact::LaneGraphSpan(row.X, row.Width, scale);
    const Gdiplus::RectF label_rect(label_span.x, row.Y, label_span.width,
                                    row.Height);
    // How much of the top band the annotation actually takes, measured rather
    // than reserved. The reservation was a flat 240 dip whatever was written
    // there, which left the value a fixed 132 dip -- and "349.5 W (350 W)"
    // does not fit in 132 dip, so a reader on a 350 W card saw
    // "349.5 W (350..." with the limit cut off. A truncated number is a
    // different number, which is the one thing this project does not let a
    // figure become.
    Gdiplus::StringFormat measure;
    measure.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
    const auto width_of = [&](const std::wstring& text, Gdiplus::Font& font) {
        if (text.empty()) return 0.0F;
        Gdiplus::RectF measured;
        graphics.MeasureString(text.c_str(), -1, &font,
                               Gdiplus::PointF(0.0F, 0.0F), &measure, &measured);
        return measured.Width;
    };
    // The box follows the row's height and the face does not, so a window
    // shortened to fit a small screen narrows the box under a face that kept
    // its size, and "VRAM %" became "VRAM...". The face steps down instead.
    Gdiplus::FontFamily label_family;
    label_font.GetFamily(&label_family);
    float label_size = label_font.GetSize();
    for (; label_size > label_font.GetSize() * 0.72F; label_size -= 0.5F) {
        Gdiplus::Font probe(&label_family, label_size, label_font.GetStyle(), Gdiplus::UnitPixel);
        if (width_of(label, probe) <= label_rect.Width) break;
    }
    Gdiplus::Font label_fitted(&label_family, label_size, label_font.GetStyle(),
                               Gdiplus::UnitPixel);
    DrawText(graphics, label, label_rect, label_fitted, color, Gdiplus::StringAlignmentNear);

    float annotation_width = 0.0F;
    if (!annotation.empty()) {
        const std::wstring annotation_text(annotation);
        const Gdiplus::RectF annotation_rect(graph_span.x, row.Y,
                                              row.Width - 240.0F * scale,
                                              22.0F * scale);
        DrawText(graphics, annotation_text, annotation_rect, label_font,
                 Gdiplus::Color(230, color.GetR(), color.GetG(), color.GetB()),
                 Gdiplus::StringAlignmentNear);
        // The annotation is drawn first and keeps what it needs; the value
        // takes the rest. They can no longer collide, and neither is sized by
        // a constant that has to be revisited when a string changes.
        annotation_width = std::min(width_of(annotation_text, label_font),
                                    annotation_rect.Width);
    }

    const auto value_span =
        compact::LaneValueSpan(row.X, row.Width, annotation_width, scale);
    const Gdiplus::RectF value_rect(value_span.x, row.Y, value_span.width,
                                    22.0F * scale);
    // Everything free is usually enough. When it is not -- a wide value under
    // a wide annotation -- step the face down rather than cut the figure, the
    // same ladder the compact cell walks.
    Gdiplus::FontFamily value_family;
    value_font.GetFamily(&value_family);
    const float base_size = value_font.GetSize();
    float value_size = base_size;
    for (; value_size > base_size * 0.72F; value_size -= 0.5F) {
        Gdiplus::Font probe(&value_family, value_size, Gdiplus::FontStyleBold,
                            Gdiplus::UnitPixel);
        if (width_of(current, probe) <= value_rect.Width) break;
    }
    Gdiplus::Font fitted(&value_family, value_size, Gdiplus::FontStyleBold,
                         Gdiplus::UnitPixel);
    DrawText(graphics, current, value_rect,
             value_size < base_size ? fitted : value_font,
             stale ? Gdiplus::Color(190, 205, 214, 226)
                   : Gdiplus::Color(255, 245, 248, 252),
             Gdiplus::StringAlignmentFar);

    const Gdiplus::RectF graph(graph_span.x, row.Y + 23.0F * scale,
                               graph_span.width, row.Height - 30.0F * scale);
    DrawMetricCurve(graphics, samples, visible_start, visible_end, graph, color, minimum, maximum,
                    member, gaps, annotate_gaps, threshold, scale);
}

}  // namespace

LRESULT OsdDragHandle::OnNcHitTest(UINT, WPARAM, const LPARAM lparam, BOOL&) {
    if (owner_ != nullptr) owner_->NotePointer();
    POINT point{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
    ScreenToClient(&point);
    return owner_ != nullptr && owner_->ToggleHit(point) ? HTCLIENT : HTCAPTION;
}

LRESULT OsdDragHandle::OnTogglePointer(UINT message, WPARAM, LPARAM point, BOOL&) {
    return owner_ != nullptr ? owner_->HandleTogglePointer(message, m_hWnd, point) : 0;
}

LRESULT OsdDragHandle::OnMouseActivate(UINT, WPARAM, LPARAM, BOOL&) { return MA_NOACTIVATE; }

LRESULT OsdDragHandle::OnWindowPosChanged(UINT, WPARAM, const LPARAM lparam, BOOL&) {
    const auto* position = reinterpret_cast<const WINDOWPOS*>(lparam);
    if (owner_ != nullptr && (position->flags & SWP_NOMOVE) == 0) {
        owner_->HandleDragMove(position->x, position->y);
    }
    return 0;
}

LRESULT OsdDragHandle::OnEnterSizeMove(UINT, WPARAM, LPARAM, BOOL&) {
    if (owner_ != nullptr) owner_->BeginMove(m_hWnd);
    return 0;
}

LRESULT OsdDragHandle::OnMoving(UINT, WPARAM, const LPARAM lparam, BOOL&) {
    // The strip is what moves, but the dashboard below it is what has to line
    // up with an edge, so the snap measures the dashboard's height.
    if (owner_ != nullptr && owner_->m_hWnd != nullptr) {
        RECT body{};
        owner_->GetWindowRect(&body);
        owner_->SnapMoving(*reinterpret_cast<RECT*>(lparam), body.bottom - body.top);
    }
    return TRUE;
}

LRESULT OsdDragHandle::OnExitSizeMove(UINT, WPARAM, LPARAM, BOOL&) {
    if (owner_ != nullptr) owner_->HandleDragEnd();
    return 0;
}

LRESULT OsdDragHandle::OnEraseBackground(UINT, WPARAM, LPARAM, BOOL&) { return 1; }

bool OsdOverlay::Initialize(HWND notification_window,
                            const telemetry::History* history,
                            const bool has_saved_position,
                            POINT saved_position,
                            bool& placement_repaired) {
    notification_window_ = notification_window;
    // Through the setter rather than assigning the member: one path in, so the
    // windowless attach and this one cannot drift apart.
    SetTelemetryHistory(history);
    placement_repaired = false;
    if (m_hWnd != nullptr) return true;

    RECT initial{0, 0, kWidthDip, kHeightDip};
    DWORD ex_style = WS_EX_LAYERED | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW |
                     WS_EX_TOPMOST;
#if GTG_OSD_CLICK_THROUGH
    ex_style |= WS_EX_TRANSPARENT;
#endif
    if (Create(nullptr, initial, L"GPU Thermal Guard OSD", WS_POPUP,
               ex_style) == nullptr) {
        return false;
    }

#if GTG_OSD_CLICK_THROUGH
    drag_handle_.SetOwner(this);
    const DWORD drag_ex_style = WS_EX_LAYERED | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW |
                                WS_EX_TOPMOST;
    // This popup is owned by the visible OSD so Windows keeps it above its
    // owner. It exists only for click-through builds, where the OSD body must
    // ignore pointer input but the narrow drag strip remains interactive.
    if (drag_handle_.Create(m_hWnd, initial, L"GPU Thermal Guard OSD drag handle",
                            WS_POPUP, drag_ex_style) == nullptr) {
        DestroyWindow();
        return false;
    }
    SetLayeredWindowAttributes(drag_handle_, 0, 1, LWA_ALPHA);
#endif

    session_notifications_registered_ =
        WTSRegisterSessionNotification(m_hWnd, NOTIFY_FOR_THIS_SESSION) != FALSE;
    if (session_notifications_registered_) {
        (void)logging::TryInfo(L"OSD session-change notification registered");
    } else {
        (void)logging::TryWarning(std::format(
            L"OSD session-change notification registration failed; error={}",
            GetLastError()));
    }

    display_status_notification_ = RegisterPowerSettingNotification(
        m_hWnd, &kSessionDisplayStatusGuid, DEVICE_NOTIFY_WINDOW_HANDLE);
    if (display_status_notification_ != nullptr) {
        (void)logging::TryInfo(L"OSD session-display notification registered");
    } else {
        (void)logging::TryWarning(std::format(
            L"OSD session-display notification registration failed; error={}",
            GetLastError()));
    }

    const Layout layout = CurrentLayout();
    if (!has_saved_position) {
        MONITORINFO info{sizeof(info)};
        GetMonitorInfoW(MonitorFromWindow(notification_window_, MONITOR_DEFAULTTOPRIMARY), &info);
        saved_position = {info.rcWork.left + MulDiv(18, static_cast<int>(GetDpiForWindow(m_hWnd)), 96),
                          info.rcWork.top + MulDiv(18, static_cast<int>(GetDpiForWindow(m_hWnd)), 96)};
    }
    placement_repaired = FitToWorkArea(saved_position, layout);
    ApplyPosition(saved_position, layout);
    const bool rendered = Render();
#ifdef GTG_FEATURE_OVERLAY
    if (rendered) overlay::integration::Start(*this);
#endif
    return rendered;
}

void OsdOverlay::Shutdown() noexcept {
#ifdef GTG_FEATURE_OVERLAY
    overlay::integration::Stop();
#endif
    toggle_gesture_.Cancel();
    fold_gesture_.Cancel();
    if (::GetCapture() == m_hWnd || ::GetCapture() == drag_handle_.m_hWnd)
        ::ReleaseCapture();
    if (m_hWnd != nullptr) {
        KillTimer(kTopmostRepairTimerId);
    }
    topmost_repair_passes_remaining_ = 0;
    topmost_repair_reason_.clear();
    display_status_.reset();
    if (display_status_notification_ != nullptr) {
        if (UnregisterPowerSettingNotification(display_status_notification_) == FALSE) {
            (void)logging::TryWarning(std::format(
                L"OSD session-display notification unregister failed; error={}",
                GetLastError()));
        }
        display_status_notification_ = nullptr;
    }
    if (session_notifications_registered_ && m_hWnd != nullptr) {
        if (WTSUnRegisterSessionNotification(m_hWnd) == FALSE) {
            (void)logging::TryWarning(std::format(
                L"OSD session-change notification unregister failed; error={}",
                GetLastError()));
        }
        session_notifications_registered_ = false;
    }
    refresh_pending_ = false;
    drag_handle_.SetOwner(nullptr);
    if (drag_handle_.m_hWnd != nullptr) drag_handle_.DestroyWindow();
    if (m_hWnd != nullptr) DestroyWindow();
    history_ = nullptr;
    notification_window_ = nullptr;
}

void OsdOverlay::SetSuppressed(const bool suppressed) {
    if (m_hWnd == nullptr || suppressed == suppressed_) return;
    if (suppressed) {
        const bool wanted = Visible();
        if (wanted) SetVisible(false);
        suppressed_ = true;
        wanted_while_suppressed_ = wanted;
        awake_after_overlay_ = false;
    } else {
        suppressed_ = false;
        if (wanted_while_suppressed_) {
            // Only this transition wakes the header, so idle does not flip in
            // and out during ordinary use.
            awake_after_overlay_ = true;
            header_idle_ = false;
            SetVisible(true);
        }
        wanted_while_suppressed_ = false;
    }
}

bool OsdOverlay::Wanted() const noexcept {
    return suppressed_ ? wanted_while_suppressed_ : Visible();
}

void OsdOverlay::SetOverlayMark(const OverlayMark mark) noexcept {
    const bool changed = mark != overlay_mark_;
    const bool was_installing = overlay_mark_ == OverlayMark::Installing;
    overlay_mark_ = mark;
    if (mark == OverlayMark::None) overlay_gesture_.Cancel();
    // The busy indicator is the O while an attach runs: it turns on its own
    // 33 ms timer over the O, so the dashboard keeps its 500 ms cadence.
    // It is shared with the actions of cells and Details, so only one started
    // here -- standing for no action -- is ever ended here.
    const bool spinning = busy_indicator_.Active() && active_action_ == CellAction::None;
    if (mark == OverlayMark::Installing) {
        if (!spinning && !busy_indicator_.Active() && !move_grab_ && Visible()) {
            const Layout layout = CurrentLayout();
            const float s = layout.scale;
            RECT window{};
            if (GetWindowRect(&window) != FALSE) {
                const float left = (compact::OverlayMarkLeftDip(TitleShown()) - 1.0F) * s;
                const float top = (12.0F - compact::kOverlayMarkHeightDip / 2.0F - 1.0F) * s;
                const int side = static_cast<int>((compact::kOverlayMarkWidthDip + 2.0F) * s + 0.5F);
                const int x = window.left + static_cast<int>(left + 0.5F);
                const int y = window.top + static_cast<int>(top + 0.5F);
                if (busy_indicator_.Begin(m_hWnd, RECT{x, y, x + side, y + side},
                                          0xEB28BEDEU, s, std::wstring{},
                                          animation::Effect::Spin)) {
                    RenderLatest();  // the dashboard's own O steps aside
                }
            }
        }
    } else if (was_installing && spinning) {
        busy_indicator_.End();
        RenderLatest();
    }
    if (changed) RequestRefresh();
}

void OsdOverlay::FlashOverlayRefusal() noexcept {
    overlay_refusal_until_ms_ = GetTickCount64() + kOverlayRefusalFlashMs;
    if (Visible()) RenderLatest();
}

bool OsdOverlay::TitleShown() const noexcept {
    const Layout layout = CurrentLayout();
    const int widest_columns = layout.columns < 0 ? -layout.columns : layout.columns;
    return !collapsed_ || compact::HeaderShowsTitle(widest_columns);
}

bool OsdOverlay::DetailsButtonHit(const POINT point) const noexcept {
    if (!ShowsDetailsButton()) return false;
    const Layout layout = CurrentLayout();
    return details::ButtonHit(point.x, point.y, layout.width, layout.drag_height);
}

bool OsdOverlay::OverlayHit(const POINT point) const noexcept {
    if (!ShowsOverlayButton()) return false;
    const Layout layout = CurrentLayout();
    return compact::OverlayMarkHit(point.x, point.y, layout.scale, TitleShown(),
                                   layout.drag_height);
}

void OsdOverlay::SetVisible(const bool should_show) {
    if (m_hWnd == nullptr) return;
    if (suppressed_) {
        // The overlay stands in for the window; remember the user's choice
        // and apply it when the game is left.
        wanted_while_suppressed_ = should_show;
        return;
    }
    if (should_show) {
        // Reconcile placement before every show. Visibility is a two-window
        // state in click-through builds and cannot be inferred from the OSD
        // body alone.
        RECT bounds{};
        GetWindowRect(&bounds);
        POINT next{bounds.left, bounds.top};
        const Layout layout = CurrentLayout();
        (void)FitToWorkArea(next, layout);
        ApplyPosition(next, layout);
        (void)Render();
        ShowWindow(SW_SHOWNOACTIVATE);
        SetWindowPos(HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        if (drag_handle_.m_hWnd != nullptr) {
            SynchronizeDragHandleToOverlay();
            drag_handle_.ShowWindow(SW_SHOWNOACTIVATE);
            drag_handle_.SetWindowPos(HWND_TOPMOST, 0, 0, 0, 0,
                SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        }
        UpdateRefreshCadence();
    } else {
        toggle_gesture_.Cancel();
        fold_gesture_.Cancel();
        details_button_gesture_.Cancel();
        if (::GetCapture() == m_hWnd ||
            (drag_handle_.m_hWnd != nullptr && ::GetCapture() == drag_handle_.m_hWnd))
            ::ReleaseCapture();
        KillTimer(kRefreshTimerId);
        KillTimer(kTopmostRepairTimerId);
        topmost_repair_passes_remaining_ = 0;
        topmost_repair_reason_.clear();
        refresh_pending_ = false;
        if (drag_handle_.m_hWnd != nullptr) drag_handle_.ShowWindow(SW_HIDE);
        EndAction();
        ShowWindow(SW_HIDE);
        // Nobody can read or close Details now, and the sampler should stop
        // sweeping for it. This is also the in-game overlay taking over. A
        // window that borrowed the expanded shape from a cell comes back as
        // the cells -- after the hide, so the change of shape is not seen.
        LeaveDetails(false);
        LeaveHostView(false);
        // After the hide, not before: the cadence is decided by asking who
        // wants frames, and this window only stops wanting them once it is
        // actually hidden.
        UpdateRefreshCadence();
    }
}

// Frames are produced while ANY output wants them.
//
// This used to be two statements inside SetVisible -- a SetTimer on show and a
// KillTimer on hide -- which made the desktop window's visibility the thing
// that decided whether the dashboard was drawn at all. With a second output
// that is "unplugging a monitor turns off the graphics card": hiding the
// desktop OSD would stop producing the frames an in-game overlay was still
// reading.
//
// Today the window is the only output, so WantsFrames is its visibility and
// the behaviour is exactly what it was. The point is that adding the second
// output is a term in WantsFrames rather than an edit to SetVisible.
void OsdOverlay::UpdateRefreshCadence() noexcept {
    if (m_hWnd == nullptr) return;
    if (WantsFrames()) {
        (void)SetTimer(kRefreshTimerId, static_cast<UINT>(kRenderIntervalMs));
    } else {
        KillTimer(kRefreshTimerId);
        refresh_pending_ = false;
        StopMarquee();
    }
}

bool OsdOverlay::Visible() const noexcept {
    return m_hWnd != nullptr && IsWindowVisible() != FALSE;
}

void OsdOverlay::RequestRefresh() noexcept {
    if (Visible()) refresh_pending_ = true;
}

void OsdOverlay::SetThresholds(const int trigger_temperature_c, const int safe_power_w,
                               const std::optional<double> maximum_power_w) noexcept {
    trigger_temperature_c_ = trigger_temperature_c;
    safe_power_w_ = safe_power_w;
    maximum_power_w_ = maximum_power_w;
}

void OsdOverlay::SetCurrentPowerLimit(
    const std::optional<double> current_power_limit_w) noexcept {
    current_power_limit_w_ = current_power_limit_w;
}

void OsdOverlay::SetStatus(const std::wstring_view status, const OsdVisual visual) {
    status_.assign(status);
    visual_ = visual;
    RequestRefresh();
}

void OsdOverlay::SetCompactLayout(const compact::Layout layout) noexcept {
    if (!compact::IsValidLayout(layout)) return;
    layout_ = layout;
    if (m_hWnd == nullptr) return;
    POINT next = Position();
    const Layout geometry = CurrentLayout();
    (void)FitToWorkArea(next, geometry);
    ApplyPosition(next, geometry);
    RequestRefresh();
}

void OsdOverlay::SetCompactLocked(const bool locked) noexcept {
    if (compact_locked_ == locked) return;
    compact_locked_ = locked;
    RequestRefresh();
}

unsigned OsdOverlay::CurrentDpi() const noexcept {
    const HWND window = m_hWnd != nullptr ? m_hWnd : drag_handle_.m_hWnd;
    return window == nullptr ? 0U : GetDpiForWindow(window);
}

namespace {

// Where a window that was `before` goes when it becomes `width` x `height`
// with its top-right corner kept, on the monitor it was on: growing from a
// left edge would otherwise put the corner on the neighbouring screen, and
// fitting decides the screen by that corner.
POINT KeepingTopRight(const RECT& before, const int width, const int height) noexcept {
    POINT next = placement::ToggleKeepingButton({before.left, before.top},
                                                before.right - before.left, width);
    MONITORINFO info{sizeof(info)};
    if (GetMonitorInfoW(MonitorFromRect(&before, MONITOR_DEFAULTTONEAREST), &info) != FALSE) {
        const RECT& bounds = info.rcMonitor;
        next.x = std::clamp(next.x, bounds.left, std::max(bounds.left, bounds.right - width));
        next.y = std::clamp(next.y, bounds.top, std::max(bounds.top, bounds.bottom - height));
    }
    return next;
}

}  // namespace

void OsdOverlay::SetScalePercent(const int scale_percent) noexcept {
    if (scale_percent_ == scale_percent) return;
    scale_percent_ = scale_percent;
    if (m_hWnd == nullptr) return;
    // Every dimension moves, so this re-measures, keeps the window on a
    // monitor, re-places and redraws. The top-right corner stays where it
    // was, as it does when the chevron or the fold changes the shape: keeping
    // the top-left took an OSD docked on the right edge off it whenever the
    // size went down (owner, 2026-11-02).
    const Layout layout = CurrentLayout();
    POINT next = Position();
    RECT before{};
    if (GetWindowRect(&before) != FALSE)
        next = KeepingTopRight(before, layout.width, layout.height);
    (void)FitToWorkArea(next, layout);
    ApplyPosition(next, layout);
    RequestRefresh();
}

void OsdOverlay::SetCardView(const bool cards) noexcept {
    if (cards_ == cards) return;
    cards_ = cards;
    // Lanes and cards share the expanded window, so nothing moves: only the
    // drawing changes, and only while expanded.
    if (!collapsed_) RenderLatest();
}

void OsdOverlay::SetNetEnabled(const bool enabled) noexcept {
    if (net_enabled_ == enabled) return;
    net_enabled_ = enabled;
    // Before Initialize there is no window to re-place; the flag alone is the
    // state Initialize sizes the first placement from.
    if (m_hWnd == nullptr) return;
    // The arrangement gains or loses a cell, so the window changes width.
    const POINT position = Position();
    const auto layout = CurrentLayout();
    POINT next = position;
    (void)FitToWorkArea(next, layout);
    ApplyPosition(next, layout);
    RenderLatest();
}

void OsdOverlay::SetRamEnabled(const bool enabled) noexcept {
    if (ram_enabled_ == enabled) return;
    ram_enabled_ = enabled;
    if (m_hWnd == nullptr) return;
    POINT next = Position();
    const Layout layout = CurrentLayout();
    (void)FitToWorkArea(next, layout);
    ApplyPosition(next, layout);
    RequestRefresh();
}

void OsdOverlay::SetFpsEnabled(const bool enabled) noexcept {
    if (fps_enabled_ == enabled) return;
    fps_enabled_ = enabled;
    if (m_hWnd == nullptr) return;
    POINT next = Position();
    const Layout layout = CurrentLayout();
    (void)FitToWorkArea(next, layout);
    ApplyPosition(next, layout);
    RequestRefresh();
}

// The default opacity is the look from before the choice existed, which is
// the opacity every alpha drawn before maps to.
static_assert(settings::kOsdBackgroundOpacityDefault == compact::kOriginalOpacityPercent);

// Only alpha changes, so no window is re-placed: the next frame, on the
// desktop and in the game's copy alike, draws it.
void OsdOverlay::SetBackgroundOpacity(const int percent) noexcept {
    const int opacity = settings::SanitizeOsdBackgroundOpacity(percent);
    if (background_opacity_ == opacity) return;
    background_opacity_ = opacity;
    RequestRefresh();
}

void OsdOverlay::SetUnsourcedRecords(const compact::RecordMask unsourced) noexcept {
    if (unsourced_ == unsourced) return;
    unsourced_ = unsourced;
    // Before Initialize the mask alone is what the first placement is sized
    // from, as for the optional records.
    if (m_hWnd == nullptr) return;
    POINT next = Position();
    const Layout layout = CurrentLayout();
    (void)FitToWorkArea(next, layout);
    ApplyPosition(next, layout);
    RequestRefresh();
}

void OsdOverlay::SetFpsSnapshot(const fps::Snapshot snapshot) noexcept {
    fps_snapshot_ = snapshot;
    RequestRefresh();
}

POINT OsdOverlay::Position() const noexcept {
    RECT bounds{};
    // The painted OSD is the placement authority. A transparent helper must
    // never be allowed to persist or restore a stale coordinate.
    if (m_hWnd != nullptr) {
        GetWindowRect(&bounds);
    } else if (drag_handle_.m_hWnd != nullptr) {
        drag_handle_.GetWindowRect(&bounds);
    }
    return {bounds.left, bounds.top};
}

LRESULT OsdOverlay::OnNcHitTest(UINT, WPARAM, const LPARAM lparam, BOOL&) {
    // Every pointer movement over the window is hit-tested first, which is
    // what makes this the place to notice it: the buttons are back before the
    // pointer reaches them, and no WM_MOUSELEAVE tracking is needed.
    NotePointer();
#if GTG_OSD_CLICK_THROUGH
    // The separate owned drag popup handles the top strip. The painted body
    // must never become a second draggable window or it can diverge from the
    // transparent helper.
    (void)lparam;
    return HTTRANSPARENT;
#else
    POINT point{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
    ScreenToClient(&point);
    // Every header control must be carved out of the caption band or Windows
    // turns the press into a window drag and no button message ever arrives --
    // which is how the Details button first shipped, drawn and dead.
    if (ToggleHit(point) || LockHit(point) || OverlayHit(point) || DetailsButtonHit(point))
        return HTCLIENT;
    if (point.y >= 0 && point.y < CurrentLayout().drag_height) return HTCAPTION;
    return HTCLIENT;
#endif
}

LRESULT OsdOverlay::OnMouseActivate(UINT, WPARAM, LPARAM, BOOL&) { return MA_NOACTIVATE; }

bool OsdOverlay::ToggleHit(const POINT point) const noexcept {
    const auto layout = CurrentLayout();
    return compact::ToggleHit(point.x, point.y, layout.width, layout.drag_height);
}

bool OsdOverlay::LockHit(const POINT point) const noexcept {
    if (!ShowsLock()) return false;
    const auto layout = CurrentLayout();
    return compact::LockHit(point.x, point.y, layout.width, layout.drag_height);
}

// Pressable only while it is shown: with the header's buttons, not its clock.
bool OsdOverlay::FoldHit(const POINT point) const noexcept {
    if (!ShowsFold() || header_idle_) return false;
    const auto layout = CurrentLayout();
    return tiny::FoldHit(point.x, point.y, layout.width, layout.height, layout.scale);
}

LRESULT OsdOverlay::OnTogglePointer(UINT message, WPARAM, LPARAM point, BOOL&) {
    return HandleTogglePointer(message, m_hWnd, point);
}

LRESULT OsdOverlay::OnDragMove(UINT, WPARAM, const LPARAM point, BOOL& handled) {
    if (drag_from_ < 0) {
        // A header button pressed and dragged moves the window, through the
        // same system move loop as the strip, so it snaps the same way.
        const bool button_held =
            ::GetCapture() == m_hWnd && (toggle_gesture_.Pressed() || lock_gesture_.Pressed() ||
                                         overlay_gesture_.Pressed() || fold_gesture_.Pressed());
        if (button_held) {
            const UINT dpi = CurrentDpi() == 0 ? USER_DEFAULT_SCREEN_DPI : CurrentDpi();
            const int drag_x = GetSystemMetricsForDpi(SM_CXDRAG, dpi);
            const int drag_y = GetSystemMetricsForDpi(SM_CYDRAG, dpi);
            const int x = GET_X_LPARAM(point);
            const int y = GET_Y_LPARAM(point);
            if (toggle_gesture_.Travelled(x, y, drag_x, drag_y) ||
                lock_gesture_.Travelled(x, y, drag_x, drag_y) ||
                overlay_gesture_.Travelled(x, y, drag_x, drag_y) ||
                fold_gesture_.Travelled(x, y, drag_x, drag_y)) {
                toggle_gesture_.Cancel();
                lock_gesture_.Cancel();
                overlay_gesture_.Cancel();
                fold_gesture_.Cancel();
                ::ReleaseCapture();
                POINT screen{x, y};
                ClientToScreen(&screen);
                SendMessageW(WM_NCLBUTTONDOWN, HTCAPTION,
                             MAKELPARAM(static_cast<short>(screen.x),
                                        static_cast<short>(screen.y)));
                return 0;
            }
        }
        // The row under the pointer, whose process the footer names.
        const int hover = DetailsRowAt({GET_X_LPARAM(point), GET_Y_LPARAM(point)});
#ifdef GTG_FEATURE_CKP
        const int work_hover = DetailsWorkLineAt({GET_X_LPARAM(point), GET_Y_LPARAM(point)});
        if (work_hover != work_hover_) {
            work_hover_ = work_hover;
            if (hover == details_hover_) RenderLatest();
        }
#endif
        if (hover != details_hover_) {
            details_hover_ = hover;
            RenderLatest();
        }
        handled = FALSE;
        return 0;
    }
    MoveDragImage({GET_X_LPARAM(point), GET_Y_LPARAM(point)});
    return 0;
}

LRESULT OsdOverlay::OnDragCursor(UINT, WPARAM, LPARAM, BOOL& handled) {
    if (drag_from_ < 0) {
        handled = FALSE;
        return 0;
    }
    POINT cursor{};
    ::GetCursorPos(&cursor);
    ::ScreenToClient(m_hWnd, &cursor);
    const Layout geometry = CurrentLayout();
    const auto grid = compact::MakeCellGrid(geometry.columns, geometry.width,
                                            geometry.scale);
    const auto placed = CurrentPlacement();
    // A release outside the rows, or more than one band below the last one,
    // changes nothing -- so say so before the reader commits to it.
    const bool droppable =
        compact::DropTargetAt(grid, placed, cursor.x, cursor.y).row >= 0;
    ::SetCursor(::LoadCursorW(nullptr, droppable ? IDC_SIZEALL : IDC_NO));
    return TRUE;
}

namespace {

Gdiplus::Color CompactAccent(const compact::Metric metric) noexcept {
    switch (metric) {
        case compact::Metric::Temperature: return {255, 255, 91, 94};
        case compact::Metric::Power: return {255, 77, 160, 255};
        case compact::Metric::Vram: return {255, 255, 173, 69};
        case compact::Metric::Gpu: return {255, 75, 214, 139};
        case compact::Metric::Cpu: return {255, 183, 121, 255};
        case compact::Metric::Ram: return {255, 255, 122, 196};
        case compact::Metric::Fps: return {255, 92, 220, 215};
        case compact::Metric::Hosts:
            return {255, 230, 204, 150};
        default:
            break;
    }
    return {255, 245, 248, 252};
}

// What is known about the frame source, in the fewest characters that stay
// true: an API name when the modules could be read, a size when one could be
// established, and nothing at all for either when it could not.
//
// The size is what the program PRESENTED, not what its engine rendered
// internally: a game upscaling with DLSS or FSR resolves into its own
// full-size swapchain and that texture never leaves the process. Reading it
// would need code inside the game.
std::wstring FpsBackendText(const fps::Snapshot& snapshot) {
    if (snapshot.status != fps::Status::Ready) return {};
    return fps::BackendLabel(snapshot.backend);
}

std::wstring FpsResolutionText(const fps::Snapshot& snapshot) {
    if (snapshot.status != fps::Status::Ready ||
        !snapshot.resolution.Known()) return {};
    return std::format(L"{}\u00d7{}", snapshot.resolution.width,
                       snapshot.resolution.height);
}

// Both, for the expanded lane, which has the width for one line.
std::wstring FpsSource(const fps::Snapshot& snapshot) {
    std::wstring text = FpsBackendText(snapshot);
    const std::wstring resolution = FpsResolutionText(snapshot);
    if (!resolution.empty()) {
        if (!text.empty()) text += L" \u00b7 ";
        text += resolution;
    }
    return text;
}

std::wstring CompactLabel(const compact::Metric metric) {
    switch (metric) {
        case compact::Metric::Temperature:
            return std::wstring(localization::Select(L"溫度", L"Temp"));
        case compact::Metric::Power:
            return std::wstring(localization::Select(L"功率", L"Power"));
        case compact::Metric::Vram: return L"VRAM";
        case compact::Metric::Gpu: return L"GPU";
        case compact::Metric::Cpu: return L"CPU";
        case compact::Metric::Ram: return L"RAM";
        case compact::Metric::Fps: return L"FPS";
        case compact::Metric::Network:
            return std::wstring(localization::Select(L"網路", L"NET"));
        case compact::Metric::Hosts:
            return std::wstring(localization::Select(L"主機", L"Hosts"));
    }
    return L"";
}

}  // namespace

bool OsdBusyIndicator::Begin(const HWND owner, const RECT& screen_rect,
                             const std::uint32_t accent, const float scale,
                             std::wstring label,
                             const animation::Effect effect) noexcept {
    try {
        End();
        accent_ = accent;
        effect_ = effect;
        scale_ = scale > 0.1F ? scale : 1.0F;
        label_ = std::move(label);
        started_ms_ = GetTickCount64();
        // Owned by the overlay so Windows keeps it above its owner, and
        // NOACTIVATE so pressing it never steals focus from the game. No
        // WS_EX_TRANSPARENT: swallowing the pointer is the point.
        const DWORD ex_style = WS_EX_LAYERED | WS_EX_NOACTIVATE |
                               WS_EX_TOOLWINDOW | WS_EX_TOPMOST;
        RECT bounds = screen_rect;   // _U_RECT wants a non-const pointer
        if (Create(owner, &bounds, nullptr, WS_POPUP, ex_style) == nullptr) {
            return false;
        }
        SetWindowPos(HWND_TOPMOST, screen_rect.left, screen_rect.top,
                     screen_rect.right - screen_rect.left,
                     screen_rect.bottom - screen_rect.top,
                     SWP_NOACTIVATE | SWP_SHOWWINDOW);
        Paint();
        // Its own cadence. The overlay keeps rendering at 500 ms throughout.
        (void)SetTimer(kAnimationTimerId, kAnimationIntervalMs);
        return true;
    } catch (...) {
        End();
        return false;
    }
}

void OsdBusyIndicator::ShowResult(std::wstring text,
                                  const std::uint32_t tint,
                                  const int bars) noexcept {
    if (m_hWnd == nullptr) return;
    try {
        result_ = std::move(text);
    } catch (...) {
        result_.clear();
    }
    result_tint_ = tint;
    result_bars_ = bars;
    showing_result_ = true;
    // The sweep has nothing left to say, so the timer stops and the figure is
    // painted once. A still frame also costs the game nothing.
    KillTimer(kAnimationTimerId);
    Paint();
}

void OsdBusyIndicator::End() noexcept {
    if (m_hWnd == nullptr) return;
    KillTimer(kAnimationTimerId);
    DestroyWindow();
    label_.clear();
    result_.clear();
    result_bars_ = -1;
    showing_result_ = false;
}

LRESULT OsdBusyIndicator::OnTimer(UINT, const WPARAM id, LPARAM, BOOL& handled) {
    if (id != kAnimationTimerId) {
        handled = FALSE;
        return 0;
    }
    Paint();
    return 0;
}

// The indicator, drawn into a surface it does not own.
//
// Deliberately does NOT clear: Paint() clears its own window because the
// window holds nothing else, but a composite draws this ON TOP of the
// dashboard, and clearing there would erase what it is meant to sit over.
// Nor does it size itself -- the caller says how big the cell is, because
// in a composite there is no window to ask.
void OsdBusyIndicator::DrawInto(Gdiplus::Graphics& graphics, const int width,
                                const int height) const {
    const float s = scale_;
    const Gdiplus::Color accent(
        static_cast<BYTE>((accent_ >> 24) & 0xFF),
        static_cast<BYTE>((accent_ >> 16) & 0xFF),
        static_cast<BYTE>((accent_ >> 8) & 0xFF),
        static_cast<BYTE>(accent_ & 0xFF));

    if (effect_ == animation::Effect::Spin) {
        // The O, turning, on nothing: this window sits exactly over the O and
        // the dashboard stops drawing its own while it does. The same two
        // arcs as the static O, rotated, warming from the accent towards the
        // overlay's yellow.
        const std::uint64_t elapsed = GetTickCount64() - started_ms_;
        const float warmth = animation::SpinWarmth(elapsed);
        const auto mix = [warmth](const BYTE from, const BYTE to) {
            return static_cast<BYTE>(static_cast<float>(from) +
                                     (static_cast<float>(to) - static_cast<float>(from)) *
                                         warmth + 0.5F);
        };
        const Gdiplus::Color ring_color(255, mix(accent.GetR(), 255), mix(accent.GetG(), 214),
                                        mix(accent.GetB(), 64));
        const float stroke = 1.3F * s;
        const float side = static_cast<float>(std::min(width, height));
        const float inset = (side - compact::kOverlayMarkWidthDip * s) / 2.0F + stroke / 2.0F;
        const Gdiplus::RectF ring((static_cast<float>(width) - side) / 2.0F + inset,
                                  (static_cast<float>(height) - side) / 2.0F + inset,
                                  side - 2.0F * inset, side - 2.0F * inset);
        Gdiplus::Pen pen(ring_color, stroke);
        pen.SetStartCap(Gdiplus::LineCapRound);
        pen.SetEndCap(Gdiplus::LineCapRound);
        const float turn = animation::SpinAngle(elapsed);
        graphics.DrawArc(&pen, ring, 305.0F + turn, 150.0F);
        graphics.DrawArc(&pen, ring, 125.0F + turn, 150.0F);
        return;
    }

    // The cell keeps its own shape and accent, so the reader sees the
    // record they clicked rather than a foreign panel appearing on top.
    //
    // Inset by half the pen. A stroke straddles its path, so a rectangle
    // flush with the bitmap loses the outer half of its right and bottom
    // edges to the edge of the surface -- the frame came out open on two
    // sides. The dashboard's own cells do not show this because they are
    // drawn inside a larger bitmap with room for the stroke to spill; this
    // window is exactly one cell, so it has none.
    const float pen_width = s;
    Gdiplus::GraphicsPath path;
    AddRoundedRectangle(
        path, {pen_width * 0.5F, pen_width * 0.5F,
               static_cast<Gdiplus::REAL>(width) - pen_width,
               static_cast<Gdiplus::REAL>(height) - pen_width}, 3.0F * s);
    Gdiplus::SolidBrush base(Gdiplus::Color(
        232, 22, 27, 36));
    graphics.FillPath(&base, &path);
    Gdiplus::Pen border(Gdiplus::Color(
        210, accent.GetR(), accent.GetG(), accent.GetB()), pen_width);
    graphics.DrawPath(&border, &path);

    Gdiplus::FontFamily family(L"Segoe UI");
    Gdiplus::Font label_font(&family, 9.0F * s, Gdiplus::FontStyleRegular,
                             Gdiplus::UnitPixel);
    DrawText(graphics, label_,
             {4.0F * s, 1.0F * s, static_cast<Gdiplus::REAL>(width) - 8.0F * s,
              14.0F * s},
             label_font, accent, Gdiplus::StringAlignmentNear);

    if (showing_result_) {
        // The figure sits where the value normally does, so the eye lands
        // in the same place it already reads this cell. One frame, no
        // timer: a still result costs a game nothing.
        // Adaptive precision keeps the common cases at full size, but a
        // three-digit figure on a very large machine still would not fit.
        // Step down until it does rather than truncate: an ellipsis in the
        // middle of a number turns it into a different number. Measured on
        // this palette, "+128 GB" needs one step and "+128.0 GB" needs
        // four, which is why precision is reduced first.
        // The mark, when the action has one. Three bars, `n` filled --
        // drawn rather than typeset, because an emoji at this size is a
        // smudge and because the palette here is already vector. The
        // unfilled bars stay visible at low alpha so the reader sees one
        // of three rather than a lone bar meaning nothing.
        float text_left = 4.0F * s;
        if (result_bars_ >= 0) {
            const float bar_width = 2.5F * s;
            const float gap = 1.5F * s;
            const float bar_base = 26.0F * s;   // bars grow upward from here
            const Gdiplus::Color mark(
                static_cast<BYTE>((result_tint_ >> 24) & 0xFF),
                static_cast<BYTE>((result_tint_ >> 16) & 0xFF),
                static_cast<BYTE>((result_tint_ >> 8) & 0xFF),
                static_cast<BYTE>(result_tint_ & 0xFF));
            for (int i = 0; i < 3; ++i) {
                const float bar_height = (3.0F + 3.0F * static_cast<float>(i)) * s;
                const bool filled = i < result_bars_;
                Gdiplus::SolidBrush brush(Gdiplus::Color(
                    static_cast<BYTE>(filled ? mark.GetA() : 60),
                    mark.GetR(), mark.GetG(), mark.GetB()));
                graphics.FillRectangle(
                    &brush, text_left + static_cast<float>(i) * (bar_width + gap),
                    bar_base - bar_height, bar_width, bar_height);
            }
            text_left += 3.0F * bar_width + 2.0F * gap + 3.0F * s;
        }
        const float box_width =
            static_cast<Gdiplus::REAL>(width) - 4.0F * s - text_left;
        Gdiplus::StringFormat measure;
        measure.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
        float point_size = 15.0F;
        for (; point_size > 10.0F; point_size -= 1.0F) {
            Gdiplus::Font probe(&family, point_size * s,
                                Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
            Gdiplus::RectF measured;
            graphics.MeasureString(result_.c_str(), -1, &probe,
                                   Gdiplus::PointF(0.0F, 0.0F), &measure,
                                   &measured);
            if (measured.Width <= box_width) break;
        }
        Gdiplus::Font result_font(&family, point_size * s,
                                  Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
        const Gdiplus::Color tint(
            static_cast<BYTE>((result_tint_ >> 24) & 0xFF),
            static_cast<BYTE>((result_tint_ >> 16) & 0xFF),
            static_cast<BYTE>((result_tint_ >> 8) & 0xFF),
            static_cast<BYTE>(result_tint_ & 0xFF));
        DrawText(graphics, result_,
                 {text_left, 14.0F * s, box_width, 22.0F * s},
                 result_font, tint, Gdiplus::StringAlignmentNear);
    } else {
        // The animation is arithmetic, drawn here and decided in
        // osd_animation.hpp. Nothing here is a progress bar: how long a
        // reclaim takes is set by the processes being trimmed, so a bar
        // filling at an invented rate would be a lie told smoothly.
        //
        // Blocks rather than glyphs. A cell is 72 x 51 dip, and characters
        // at that size are texture rather than symbols; four-dip blocks
        // read as falling at a glance.
        const std::uint64_t elapsed = GetTickCount64() - started_ms_;
        const float block = animation::kBlockDip * s;
        const float field_left = 4.0F * s;
        const float field_top = 16.0F * s;
        const int columns =
            animation::BlocksAcross(static_cast<float>(width) / s - 8.0F);
        const int rows = animation::BlocksAcross(
            static_cast<float>(height) / s - 19.0F);
        // One brush recoloured per block rather than one per block: at 33
        // ms a cell can light a hundred blocks a frame, and a GDI+ object
        // each would be churn paid for by the game.
        Gdiplus::SolidBrush brush(accent);
        for (int cx = 0; cx < columns; ++cx) {
            for (int cy = 0; cy < rows; ++cy) {
                const float level = animation::IntensityAt(
                    effect_, cx, cy, columns, rows, elapsed);
                if (level <= 0.0F) continue;
                // The record's own accent, so the cell keeps its identity
                // while it works. Squared, so the trail falls away quickly
                // and the head stays the thing the eye lands on.
                const auto alpha =
                    static_cast<BYTE>(25.0F + 220.0F * level * level);
                brush.SetColor(Gdiplus::Color(alpha, accent.GetR(),
                                              accent.GetG(),
                                              accent.GetB()));
                graphics.FillRectangle(
                    &brush, field_left + static_cast<float>(cx) * block,
                    field_top + static_cast<float>(cy) * block,
                    block - 1.0F * s, block - 1.0F * s);
            }
        }
    }
}

void OsdBusyIndicator::Paint() noexcept {
    if (m_hWnd == nullptr) return;
    RECT rect{};
    if (GetWindowRect(&rect) == FALSE) return;
    const int width = rect.right - rect.left;
    const int height = rect.bottom - rect.top;
    if (width <= 0 || height <= 0) return;

    const HDC screen = ::GetDC(nullptr);
    if (screen == nullptr) return;
    const HDC memory = CreateCompatibleDC(screen);
    if (memory == nullptr) {
        ::ReleaseDC(nullptr, screen);
        return;
    }
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(info.bmiHeader);
    info.bmiHeader.biWidth = width;
    info.bmiHeader.biHeight = -height;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    const HBITMAP bitmap =
        CreateDIBSection(screen, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (bitmap == nullptr) {
        DeleteDC(memory);
        ::ReleaseDC(nullptr, screen);
        return;
    }
    const HGDIOBJ previous = SelectObject(memory, bitmap);

    {
        Gdiplus::Graphics graphics(memory);
        graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        graphics.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);
        graphics.Clear(Gdiplus::Color(0, 0, 0, 0));

        DrawInto(graphics, width, height);
    }

    POINT source{0, 0};
    POINT position{rect.left, rect.top};
    SIZE size{width, height};
    BLENDFUNCTION blend{};
    blend.BlendOp = AC_SRC_OVER;
    blend.SourceConstantAlpha = 255;
    blend.AlphaFormat = AC_SRC_ALPHA;
    (void)UpdateLayeredWindow(m_hWnd, screen, &position, &size, memory, &source,
                              0, &blend, ULW_ALPHA);

    SelectObject(memory, previous);
    DeleteObject(bitmap);
    DeleteDC(memory);
    ::ReleaseDC(nullptr, screen);
}

namespace {

// Set while a directory is being shown: one at a time.
std::atomic<bool> showing_directory{false};

// Shows `directory` in the reader's Explorer, if it is a directory on a fixed
// local drive. GTG is elevated and the path came from another process's
// memory, so it is opened as a folder whatever it turns out to be -- the
// Folder class's "open", never the path's own, which for a program is to run
// it, elevated. Explorer hands a window an elevated program asks for to the
// reader's own, unelevated shell.
void ShowDirectoryNow(const std::wstring& directory) noexcept {
    if (!details::ShowableDirectory(directory)) return;
    const wchar_t root[]{directory[0], L':', L'\\', L'\0'};
    if (GetDriveTypeW(root) != DRIVE_FIXED) return;
    const DWORD attributes = GetFileAttributesW(directory.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
        return;
    // As the shell asks of its callers: an STA, without OLE1 DDE.
    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    SHELLEXECUTEINFOW info{};
    info.cbSize = sizeof(info);
    info.fMask = SEE_MASK_CLASSNAME | SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
    info.lpVerb = L"open";
    info.lpFile = directory.c_str();
    info.lpClass = L"Folder";
    info.nShow = SW_SHOWNORMAL;
    (void)ShellExecuteExW(&info);
    if (SUCCEEDED(com)) CoUninitialize();
}

// On a thread of its own, detached: a call into the shell has no bound, and
// nothing of the OSD may wait on Explorer. The thread holds its own copy of
// the path and touches nothing else. False when one is already opening.
bool ShowDirectory(std::wstring directory) noexcept {
    bool idle = false;
    if (!showing_directory.compare_exchange_strong(idle, true, std::memory_order_acq_rel))
        return false;
    try {
        std::thread([directory = std::move(directory)]() noexcept {
            ShowDirectoryNow(directory);
            showing_directory.store(false, std::memory_order_release);
        }).detach();
        return true;
    } catch (...) {
        showing_directory.store(false, std::memory_order_release);
        return false;
    }
}

}  // namespace

// A double-click on a cell activates that record. Only while the dashboard is
// locked: unlocked is arrange mode and keeps the drag gesture it already has,
// so the two can never be confused with one another. A record's own action
// comes first; a record without one opens Details, sorted by its own column
// or by GPU's (details::ColumnFor). The lanes and cards have no actions, so
// any of them opens Details; a compact cell lends Details the expanded shape
// until it closes. Hosts is the exception everywhere: it opens the Host View
// on the host pressed, and lends it the shape the same way. In Details, a row shows where its process works, where
// that says anything (details::NameFor).
LRESULT OsdOverlay::OnCellActivate(UINT, WPARAM, const LPARAM point, BOOL& handled) {
    if (!collapsed_) {
#if !GTG_OSD_CLICK_THROUGH
        if (ShowsDetails()) {
            const topapp::DetailsRow* row =
                ListedDetailsRow(DetailsRowAt({GET_X_LPARAM(point), GET_Y_LPARAM(point)}));
            if (row != nullptr) {
                const auto& who = row->representatives[static_cast<std::size_t>(*details_record_)];
                if (!who.folder.empty()) (void)ShowDirectory(who.directory);
            }
        } else if (ShowsHostView()) {
            // The second press of a double-click is still a press: paging
            // quickly must not lose every other step.
            return HandleTogglePointer(WM_LBUTTONDOWN, m_hWnd, point);
        } else if (!details_record_) {
            const Layout layout = CurrentLayout();
            const float s = layout.scale;
            const auto placed = CurrentPlacement();
            const int slot = details::ExpandedSlotAt(
                cards_, placed.count, static_cast<float>(layout.width) / s,
                static_cast<float>(layout.height) / s, static_cast<float>(GET_X_LPARAM(point)) / s,
                static_cast<float>(GET_Y_LPARAM(point)) / s);
            if (slot >= 0) {
                const compact::Metric metric = placed.cells[static_cast<std::size_t>(slot)];
                if (metric == compact::Metric::Hosts) {
                    const auto peer = HostViewPeerAt({GET_X_LPARAM(point), GET_Y_LPARAM(point)});
                    if (peer) OpenHostView(*peer);
                } else {
                    OpenDetails(details::ColumnFor(metric));
                }
            }
        }
#endif
        return 0;
    }
    if (!compact_locked_ || !ShowsLock()) {
        handled = FALSE;
        return 0;
    }
    // The indicator's existence is the guard. No second boolean to fall out of
    // step with what the reader can see.
    if (busy_indicator_.Active()) return 0;

    const auto geometry = CurrentLayout();
    const auto grid = compact::MakeCellGrid(geometry.columns, geometry.width,
                                            geometry.scale);
    const auto placed = CurrentPlacement();
    const POINT cursor{GET_X_LPARAM(point), GET_Y_LPARAM(point)};
    // The fold control overlaps the foot of the bottom-right cell. A quick
    // second press there is the reader clicking the control again, not asking
    // that record for its action.
    if (FoldHit(cursor)) return 0;
    const int slot = compact::CellSlotAt(grid, placed, cursor.x, cursor.y);
    if (slot < 0) return 0;
    // Two records have an action of their own, Hosts opens the Host View, and
    // every other one opens Details.
    const compact::Metric metric = placed.cells[static_cast<std::size_t>(slot)];
    if (metric == compact::Metric::Hosts) {
        if (const auto peer = HostViewPeerAt(cursor)) OpenHostViewFromCompact(*peer);
        return 0;
    }
    if (!details::CellHasAction(metric)) {
        OpenDetailsFromCompact(details::ColumnFor(metric));
        return 0;
    }
    switch (metric) {
        case compact::Metric::Ram: BeginReclaim(slot); break;
        case compact::Metric::Network: BeginNetworkProbe(slot); break;
        default: break;
    }
    return 0;
}

bool OsdOverlay::BeginAction(const int slot, const compact::Metric metric,
                             std::wstring label) noexcept {
    try {
        // The indicator is its own topmost window; never over a game that the
        // overlay is standing in for.
        if (!Visible()) return false;
        if (busy_indicator_.Active()) return false;
        if (action_worker_.joinable()) action_worker_.join();

        const auto geometry = CurrentLayout();
        RECT window_rect{};
        if (GetWindowRect(&window_rect) == FALSE) return false;
        // Round, do not truncate. A cell is 51 dip tall, which is 127.5 px at
        // 250 % scaling; truncating made the indicator a pixel short and left
        // the cell's own border showing along its bottom and right, which is
        // exactly what the owner saw. Truncation always loses on the far edge,
        // never the near one, so the artefact only ever appeared on two sides.
        const auto round_to_px = [](const float value) {
            return static_cast<int>(value + 0.5F);
        };
        // A cell's box, or for Details' action a cell-sized box over the
        // control and the headings under it.
        float origin_x = 0.0F;
        float origin_y = 0.0F;
        float box_width = 0.0F;
        if (slot >= 0) {
            const auto grid =
                compact::MakeCellGrid(geometry.columns, geometry.width, geometry.scale);
            const auto origin = compact::CellOriginAt(grid, CurrentPlacement(), slot);
            origin_x = origin.x;
            origin_y = origin.y;
            box_width = grid.cell_width_dip * geometry.scale;
        } else {
            if (!ShowsDetails()) return false;
            const float s = geometry.scale;
            const auto box = details::BusyBox(details::MakeGeometry(
                static_cast<float>(geometry.width) / s, static_cast<float>(geometry.height) / s,
                static_cast<int>(topapp::kDetailsRows)));
            origin_x = box.x * s;
            origin_y = box.y * s;
            box_width = box.width * s;
        }
        action_slot_ = slot;
        const int left = window_rect.left + round_to_px(origin_x);
        const int top = window_rect.top + round_to_px(origin_y);
        const RECT cell{left, top, left + round_to_px(box_width),
                        top + round_to_px(compact::kCellHeightDip * geometry.scale)};

        const Gdiplus::Color accent = Accent(metric);
        const std::uint32_t argb =
            (static_cast<std::uint32_t>(accent.GetA()) << 24) |
            (static_cast<std::uint32_t>(accent.GetR()) << 16) |
            (static_cast<std::uint32_t>(accent.GetG()) << 8) |
            static_cast<std::uint32_t>(accent.GetB());
        // The house effect. Neither action has progress to report -- a
        // reclaim's length is set by the processes being trimmed and the
        // probe's by a fixed window -- so whatever is drawn here must not look
        // like it is counting down to anything.
        if (!busy_indicator_.Begin(
                m_hWnd, cell, argb, geometry.scale,
                label.empty() ? std::wstring(CompactLabel(metric)) : std::move(label),
                animation::kDefaultEffect)) {
            return false;
        }

        action_started_ms_ = GetTickCount64();
        action_visible_until_ms_ = 0;
        action_result_until_ms_ = 0;
        action_done_.store(false, std::memory_order_release);

        // The teardown poll is deliberately coarse: it only has to notice that
        // the work finished and that the minimum has elapsed. The animation
        // runs on the indicator's own timer, not this one.
        (void)SetTimer(kActionTimerId, kActionPollIntervalMs);
        return true;
    } catch (...) {
        EndAction();
        return false;
    }
}

void OsdOverlay::BeginReclaim(const int slot) noexcept {
    reclaim_outcome_ = sysmem::reclaim::Outcome{};
    if (!BeginAction(slot, compact::Metric::Ram)) return;
    active_action_ = CellAction::Reclaim;
    try {

        // Its own thread. Never the protection worker, and never this one: on
        // the message loop the trim would stall the loop, which would also
        // stop the indicator animating. The animation is not decoration, it is
        // evidence that the work is somewhere else.
        const sysmem::reclaim::Policy policy = reclaim_policy_;
        action_worker_ = std::thread([this, policy]() noexcept {
            sysmem::reclaim::Outcome outcome;
            try {
                outcome = sysmem::reclaim::Run(policy);
            } catch (...) {
                // A reclaim that throws must still take its indicator down.
            }
            reclaim_outcome_ = outcome;
            action_done_.store(true, std::memory_order_release);
        });
    } catch (...) {
        EndAction();
    }
}

// Measure the foreground program's path and report what the stack already
// knows about it.
//
// Note what is NOT here: nothing is sent, nothing is opened, nothing is
// resolved for the purpose of timing it. Every figure comes from counters the
// TCP stack kept whether or not this program asked. That is why the action can
// be honest about improving nothing -- it never claimed to be a test.
void OsdOverlay::BeginNetworkProbe(const int slot) noexcept {
    net_verdict_ = net::Verdict{};
    net_status_ = net::ProbeStatus::NoLibrary;
    if (!BeginAction(slot, compact::Metric::Network)) return;
    active_action_ = CellAction::Network;
    try {
        // Its own thread, for the same reason the reclaim has one -- but here
        // the thread also sleeps out the measurement window, and doing that on
        // the message loop would stop the very animation that tells the reader
        // the work is somewhere else.
        action_worker_ = std::thread([this]() noexcept {
            net::Verdict verdict;
            net::ProbeStatus status = net::ProbeStatus::NoLibrary;
            if (net_stub_) {
                verdict = net_stub_->first;
                status = net_stub_->second;
                net_verdict_ = verdict;
                net_status_ = status;
                action_done_.store(true, std::memory_order_release);
                return;
            }
            try {
                net::Probe probe;
                if (probe.Begin()) {
                    probe.Attempt();
                    Sleep(static_cast<DWORD>(net::action::kMeasureWindowMs));
                    verdict = probe.Finish();
                }
                status = probe.status();
            } catch (...) {
                // A probe that throws must still take its indicator down.
            }
            net_verdict_ = verdict;
            net_status_ = status;
            action_done_.store(true, std::memory_order_release);
        });
    } catch (...) {
        EndAction();
    }
}

// End the selected process. The work is not the action worker's: EndAction
// joins that one, and it runs on collapsing, leaving Details, a display
// change and a session lock -- a join on a job that can wait 8 s would freeze
// the OSD. The job is endtask::Job's, polled here, and it outlives the
// indicator.
void OsdOverlay::BeginEnd(const endtask::Mode mode) noexcept {
    if (!details_selected_ || !details_record_ || end_job_.Busy()) return;
    try {
        const details::Selection target = *details_selected_;
        if (!BeginAction(-1, MetricOf(*details_record_), target.name)) return;
        active_action_ = CellAction::End;
        end_target_ = target;
        if (!end_job_.Start({target.pid, target.created, target.name}, mode)) {
            end_target_.reset();
            EndAction();
        }
    } catch (...) {
        end_target_.reset();
        EndAction();
    }
}

// A finished job's report, applied to the selection it was started from: an
// app that stayed open is offered Force, and a process that is gone is no
// longer selected. Another selection since is left alone.
void OsdOverlay::ApplyEndReport(const endtask::Report& report) noexcept {
    const bool same = end_target_ && details_selected_ && *end_target_ == *details_selected_;
    end_target_.reset();
    if (!same) return;
    switch (report.outcome) {
        case endtask::Outcome::StillOpen:
            details_force_offered_ = true;
            break;
        case endtask::Outcome::Closed:
        case endtask::Outcome::Ended:
        case endtask::Outcome::Gone:
            ClearDetailsSelection();
            break;
        default:
            break;
    }
    if (m_hWnd != nullptr) RequestRefresh();
}

void OsdOverlay::EndAction() noexcept {
    action_slot_ = -1;
    if (m_hWnd != nullptr) KillTimer(kActionTimerId);
    busy_indicator_.End();
    if (action_worker_.joinable()) {
        // Every worker is bounded -- the reclaim by reclaim::BudgetSpent, the
        // probe by its measurement window -- so this join cannot wait
        // indefinitely. Without that, a topmost window that swallows input
        // would be stuck over the reader's screen.
        action_worker_.join();
    }
    active_action_ = CellAction::None;
    action_started_ms_ = 0;
    action_visible_until_ms_ = 0;
    action_result_until_ms_ = 0;
    action_done_.store(false, std::memory_order_release);
    if (m_hWnd != nullptr) RequestRefresh();
}

LRESULT OsdOverlay::OnOverlayTimer(UINT, const WPARAM id, LPARAM, BOOL& handled) {
    if (id == kConfirmTimerId) {
        // An armed End or Force that was not pressed again goes back to
        // asking for a first press.
        KillTimer(kConfirmTimerId);
        if (details_armed_until_ != 0) {
            details_armed_until_ = 0;
            RequestRefresh();
        }
        return 0;
    }
    if (id != kActionTimerId) {
        handled = FALSE;
        return 0;
    }
    const std::uint64_t now = GetTickCount64();
    if (!busy_indicator_.Active() || active_action_ == CellAction::None) {
        KillTimer(kActionTimerId);
        return 0;
    }
    // How long this particular action is allowed to take, and how long its
    // answer stays up. The rest of this function is identical for every
    // action, which is why only the numbers are chosen here.
    std::uint64_t minimum_visible_ms = sysmem::reclaim::kMinimumVisibleMs;
    std::uint64_t result_hold_ms = sysmem::reclaim::kResultHoldMs;
    std::uint64_t budget_ms = sysmem::reclaim::kWorkBudgetMs;
    if (active_action_ == CellAction::Network) {
        minimum_visible_ms = net::action::kMinimumVisibleMs;
        result_hold_ms = net::action::kResultHoldMs;
        budget_ms = net::action::kWorkBudgetMs;
    } else if (active_action_ == CellAction::End) {
        minimum_visible_ms = endtask::kMinimumVisibleMs;
        result_hold_ms = endtask::kResultHoldMs;
        budget_ms = endtask::kWorkBudgetMs;
    }
    // Written once. "Is this deadline behind us" is not a rule belonging to
    // either action, and giving each its own copy is how the two would drift.
    const auto elapsed = [now](const std::uint64_t deadline) {
        return deadline != 0 && now >= deadline;
    };
    // The end job is not the action worker and keeps its own state.
    const bool done = active_action_ == CellAction::End
                          ? !end_job_.Busy()
                          : action_done_.load(std::memory_order_acquire);

    if (done) {
        if (action_visible_until_ms_ == 0) {
            // Work can finish faster than a reader can perceive. The floor is
            // what stops the indicator flashing past and inviting a second
            // click at the very moment the first one is still settling.
            action_visible_until_ms_ =
                action_started_ms_ + minimum_visible_ms;
        }
        if (!elapsed(action_visible_until_ms_)) return 0;
        // The rain has run its course. Say what happened, in the cell, for a
        // moment. Nothing pops up and nothing takes focus: the reader is in a
        // game and an interruption would cost more than the answer is worth.
        if (action_result_until_ms_ == 0) {
            if (!ReportActionResult(now)) {
                EndAction();
                return 0;
            }
            action_result_until_ms_ = now + result_hold_ms;
            return 0;
        }
        if (elapsed(action_result_until_ms_)) EndAction();
        return 0;
    }
    // Each worker has its own budget, but if one were ever to overrun even
    // that, the indicator must still come down rather than live on the
    // reader's screen. Twice the budget is generous and finite.
    if (now > action_started_ms_ && now - action_started_ms_ > budget_ms * 2) {
        EndAction();
    }
    return 0;
}

// What the finished action puts in the cell. False means there is nothing
// worth showing and the indicator should simply go away.
bool OsdOverlay::ReportActionResult(const std::uint64_t now) noexcept {
    switch (active_action_) {
        case CellAction::Reclaim: {
            // One record per invocation. Unlike the RAM telemetry beside it,
            // this is a user-initiated system-level action: it changed other
            // processes, and someone asking later why a machine behaved oddly
            // deserves to find out that it happened. Written after the fact,
            // on the message loop, through the try-only admission -- a full
            // queue drops it rather than waiting.
            (void)logging::TryInfo(std::format(
                L"host memory reclaim: considered={} trimmed={} would_trim={} "
                L"failed={} skipped={} cache_flushed={} timed_out={} dry_run={} "
                L"freed_gib={:.2f} elapsed_ms={}",
                reclaim_outcome_.considered, reclaim_outcome_.trimmed,
                reclaim_outcome_.would_trim,
                reclaim_outcome_.failed, reclaim_outcome_.skipped,
                reclaim_outcome_.cache_flushed ? 1 : 0,
                reclaim_outcome_.timed_out ? 1 : 0,
                reclaim_policy_.dry_run ? 1 : 0,
                sysmem::reclaim::FreedGib(reclaim_outcome_),
                now > action_started_ms_ ? now - action_started_ms_ : 0));
            if (!sysmem::reclaim::HasResultToShow(reclaim_outcome_,
                                                  reclaim_policy_.dry_run)) {
                return false;
            }
            busy_indicator_.ShowResult(FormatReclaimResult(reclaim_outcome_),
                                       ReclaimResultTint(reclaim_outcome_));
            return true;
        }
        case CellAction::Network: {
            // Recorded the same way and for a weaker reason: this action
            // changed nothing on the machine. It is logged so that a verdict
            // the reader disputes can be checked against what was measured,
            // rather than argued from memory.
            (void)logging::TryInfo(std::format(
                L"network verdict: status={} grade={} rtt_ms={} connections={} "
                L"elapsed_ms={}",
                static_cast<int>(net_status_),
                static_cast<int>(net_verdict_.grade), net_verdict_.rtt_ms,
                net_verdict_.connections,
                now > action_started_ms_ ? now - action_started_ms_ : 0));
            // Always shown, including every way it can fail. A reclaim that
            // freed nothing has nothing to say; a probe that measured nothing
            // has something specific to say, and "idle" or "denied" is the
            // answer to the question the reader just asked.
            busy_indicator_.ShowResult(
                net::action::ResultText(net_verdict_, net_status_),
                net::action::TintFor(net_verdict_.grade),
                net::action::BarsFor(net_verdict_.grade));
            return true;
        }
        case CellAction::End: {
            // The job logged itself; here it is only shown, and applied to
            // the selection.
            const auto report = end_job_.Take();
            if (!report) return false;
            ApplyEndReport(*report);
            try {
                busy_indicator_.ShowResult(EndResultText(*report), EndResultTint(*report));
            } catch (...) {
                return false;
            }
            return true;
        }
        case CellAction::None: break;
    }
    return false;
}

void OsdOverlay::BeginDragImage(const compact::Metric metric,
                                const compact::CellGrid& grid,
                                const POINT cursor,
                                const POINT cell_origin) noexcept {
    try {
        EndDragImage();
        drag_metric_ = metric;
        drag_hotspot_ = {cursor.x - cell_origin.x, cursor.y - cell_origin.y};
        // Rounded, not truncated, as the busy indicator learned: truncation
        // always loses on the far edge, so the right and bottom came up short.
        const int width =
            static_cast<int>(grid.cell_width_dip * grid.scale + 0.5F);
        const int height =
            static_cast<int>(compact::kCellHeightDip * grid.scale + 0.5F);
        if (width <= 0 || height <= 0) return;

        const DWORD ex_style = WS_EX_LAYERED | WS_EX_TRANSPARENT |
                               WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW |
                               WS_EX_TOPMOST;
        RECT bounds{0, 0, width, height};
        // Owned by the overlay so Windows keeps it above its owner, the same
        // arrangement the click-through drag strip already relies on.
        if (drag_image_.Create(m_hWnd, bounds, nullptr, WS_POPUP, ex_style) ==
            nullptr)
            return;

        ScopedScreenDc screen;
        if (screen.value == nullptr) { EndDragImage(); return; }
        ScopedMemoryDc memory(screen.value);
        if (memory.value == nullptr) { EndDragImage(); return; }
        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        info.bmiHeader.biWidth = width;
        info.bmiHeader.biHeight = -height;
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        info.bmiHeader.biCompression = BI_RGB;
        void* pixels = nullptr;
        ScopedBitmap bitmap;
        bitmap.value = CreateDIBSection(screen.value, &info, DIB_RGB_COLORS,
                                        &pixels, nullptr, 0);
        if (bitmap.value == nullptr) { EndDragImage(); return; }
        const HGDIOBJ previous = SelectObject(memory.value, bitmap.value);
        ScopedSelection selection{memory.value, previous};
        {
            Gdiplus::Graphics graphics(memory.value);
            graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
            graphics.SetTextRenderingHint(
                Gdiplus::TextRenderingHintClearTypeGridFit);
            const Gdiplus::Color accent = CompactAccent(metric);
            // Inset by half the pen. A stroke straddles its path, so a face
            // flush with the bitmap lost the outer half of its right and
            // bottom edges to the edge of the surface (owner, 2026-10-08:
            // the dragged cell was not symmetric) -- the same defect the busy
            // indicator fixed, in the same way.
            const float pen_width = grid.scale;
            const Gdiplus::RectF face(pen_width * 0.5F, pen_width * 0.5F,
                                      static_cast<float>(width) - pen_width,
                                      static_cast<float>(height) - pen_width);
            Gdiplus::GraphicsPath rounded;
            AddRoundedRectangle(rounded, face, 3.0F * grid.scale);
            Gdiplus::SolidBrush fill(Gdiplus::Color(
                150, accent.GetR(), accent.GetG(), accent.GetB()));
            graphics.FillPath(&fill, &rounded);
            Gdiplus::Pen border(Gdiplus::Color(220, accent.GetR(), accent.GetG(),
                                               accent.GetB()),
                                pen_width);
            graphics.DrawPath(&border, &rounded);
            Gdiplus::FontFamily family(L"Segoe UI");
            Gdiplus::Font font(&family, 9.0F * grid.scale,
                               Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
            DrawText(graphics, CompactLabel(metric),
                     {4.0F * grid.scale, 0.0F,
                      static_cast<float>(width) - 8.0F * grid.scale,
                      static_cast<float>(height)},
                     font, Gdiplus::Color(255, 16, 26, 38),
                     Gdiplus::StringAlignmentNear);
            graphics.Flush(Gdiplus::FlushIntentionSync);
        }
        POINT origin{cursor.x - drag_hotspot_.x, cursor.y - drag_hotspot_.y};
        ::ClientToScreen(m_hWnd, &origin);
        POINT source{};
        SIZE size{width, height};
        BLENDFUNCTION blend{AC_SRC_OVER, 0, 235, AC_SRC_ALPHA};
        ::UpdateLayeredWindow(drag_image_, screen.value, &origin, &size,
                              memory.value, &source, 0, &blend, ULW_ALPHA);
        ::ShowWindow(drag_image_, SW_SHOWNOACTIVATE);
    } catch (...) {
        EndDragImage();
    }
}

void OsdOverlay::MoveDragImage(const POINT cursor) noexcept {
    if (drag_image_.m_hWnd == nullptr) return;
    POINT origin{cursor.x - drag_hotspot_.x, cursor.y - drag_hotspot_.y};
    ::ClientToScreen(m_hWnd, &origin);
    // Static content: this is a move, not a repaint.
    ::SetWindowPos(drag_image_, HWND_TOPMOST, origin.x, origin.y, 0, 0,
                   SWP_NOSIZE | SWP_NOACTIVATE);
}

void OsdOverlay::EndDragImage() noexcept {
    if (drag_image_.m_hWnd != nullptr) drag_image_.DestroyWindow();
}

void OsdOverlay::FinishArrangement(const int from_slot, const POINT point) noexcept {
    const Layout geometry = CurrentLayout();
    const auto placed = CurrentPlacement();
    const auto grid = compact::MakeCellGrid(geometry.columns, geometry.width,
                                            geometry.scale);
    // Read against the dragged image's origin, not the cursor: the reader is
    // aiming a block they can see, not a point they cannot.
    const POINT origin{point.x - drag_hotspot_.x, point.y - drag_hotspot_.y};
    const auto plan = compact::PlanDrop(grid, placed, origin.x, origin.y);
    const auto next = compact::ApplyPlan(layout_, placed, from_slot, plan);
    if (next.order == layout_.order && next.breaks == layout_.breaks) return;
    SetCompactLayout(next);
    RenderLatest();
}

LRESULT OsdOverlay::HandleTogglePointer(const UINT message, const HWND input_window,
                                       const LPARAM point) noexcept {
    const POINT cursor{GET_X_LPARAM(point), GET_Y_LPARAM(point)};
    const Layout geometry = CurrentLayout();
    const bool on_chevron =
        compact::ToggleHit(cursor.x, cursor.y, geometry.width, geometry.drag_height);
    const bool on_lock = ShowsLock() &&
        compact::LockHit(cursor.x, cursor.y, geometry.width, geometry.drag_height);
    const bool on_overlay = OverlayHit(cursor);
    const bool on_fold = FoldHit(cursor);
    const bool on_details_button = DetailsButtonHit(cursor);
    // Details' back control, its title control where there is one, its
    // column headings and its rows.
    details::Hit on_details{};
    if (ShowsDetails()) {
        const float s = geometry.scale;
        const auto box = details::MakeGeometry(static_cast<float>(geometry.width) / s,
                                               static_cast<float>(geometry.height) / s,
                                               static_cast<int>(topapp::kDetailsRows));
        on_details = details::HitTest(box, static_cast<float>(cursor.x) / s,
                                      static_cast<float>(cursor.y) / s,
                                      DetailsControl() != details::Action::None);
    }
    // The Host View's back, pager halves and chips.
    const host_view::Hit on_host_view = ShowsHostView() ? HostViewHitAt(cursor) : host_view::Hit{};

    if (message == WM_LBUTTONDOWN) {
        if (on_overlay) {
            overlay_gesture_.Press(true, cursor.x, cursor.y);
            ::SetCapture(input_window);
            return 0;
        }
        // Before the cells: the control's press area takes the foot of the
        // bottom-right cell, which is otherwise where an unlocked drag begins.
        if (on_fold) {
            fold_gesture_.Press(true, cursor.x, cursor.y);
            ::SetCapture(input_window);
            return 0;
        }
        if (on_lock) {
            lock_gesture_.Press(true, cursor.x, cursor.y);
            ::SetCapture(input_window);
            return 0;
        }
        if (on_details_button) {
            details_button_gesture_.Press(true, cursor.x, cursor.y);
            ::SetCapture(input_window);
            return 0;
        }
        if (on_details.target != details::Target::None) {
            details_gesture_.Press(true, cursor.x, cursor.y);
            details_pressed_ = on_details;
            // Who a row press is about is decided now: by the release a new
            // table may have put another app in that place.
            details_press_selection_.reset();
            if (on_details.target == details::Target::Row && details_record_) {
                if (const topapp::DetailsRow* row = ListedDetailsRow(on_details.row))
                    details_press_selection_ = details::SelectionOf(*row, *details_record_);
            }
            ::SetCapture(input_window);
            return 0;
        }
        if (on_host_view.target != host_view::Target::None) {
            host_view_gesture_.Press(true, cursor.x, cursor.y);
            host_view_pressed_ = on_host_view;
            ::SetCapture(input_window);
            return 0;
        }
        // A press only begins a drag when it lands squarely on a cell, so an
        // aim that misses leaves the chevron and the drag bar their own input.
        if (Arrangeable()) {
            const auto placed =
                CurrentPlacement();
            const int slot = compact::CellSlotAt(
                compact::MakeCellGrid(geometry.columns, geometry.width,
                                      geometry.scale),
                placed, cursor.x, cursor.y);
            if (slot >= 0) {
                drag_from_ = slot;
                ::SetCapture(input_window);
                const auto grid = compact::MakeCellGrid(
                    geometry.columns, geometry.width, geometry.scale);
                const auto origin = compact::CellOriginAt(grid, placed, slot);
                BeginDragImage(placed.cells[static_cast<std::size_t>(slot)],
                               grid, cursor,
                               POINT{static_cast<LONG>(origin.x),
                                     static_cast<LONG>(origin.y)});
                return 0;
            }
        }
        toggle_gesture_.Press(on_chevron, cursor.x, cursor.y);
        if (on_chevron) ::SetCapture(input_window);
        return 0;
    }

    if (message == WM_LBUTTONUP) {
        const bool captured = ::GetCapture() == input_window;
        // Every gesture is settled and capture released exactly once, whichever
        // one was in flight; the outcomes are mutually exclusive.
        const int from_slot = drag_from_;
        drag_from_ = -1;
        const bool lock_click = lock_gesture_.Release(on_lock && captured);
        const bool overlay_click = overlay_gesture_.Release(on_overlay && captured);
        const bool fold_click = fold_gesture_.Release(on_fold && captured);
        const bool details_button_click =
            details_button_gesture_.Release(on_details_button && captured);
        // Released on what it was pressed on: a press on one heading and a
        // release on the next sorts by neither.
        const bool details_click =
            details_gesture_.Release(captured && on_details == details_pressed_);
        const details::Hit details_hit = details_pressed_;
        details_pressed_ = {};
        // Taken before the capture is released: losing capture cancels every
        // gesture, and this one is being settled, not cancelled.
        std::optional<details::Selection> pressed_selection = std::move(details_press_selection_);
        details_press_selection_.reset();
        // Released on what it was pressed on, as for Details.
        const bool host_view_click =
            host_view_gesture_.Release(captured && on_host_view == host_view_pressed_);
        const host_view::Hit host_view_hit = host_view_pressed_;
        host_view_pressed_ = {};
        const bool toggle = toggle_gesture_.Release(on_chevron && captured);
        if (captured) ::ReleaseCapture();
        EndDragImage();
        if (from_slot >= 0) {
            if (captured) FinishArrangement(from_slot, cursor);
        } else if (details_click) {
            if (details_hit.target == details::Target::Sort) {
                // The reader's column from now on, GPU included. A selection
                // was the representative of the old column; it goes.
                details_record_ = details_hit.column;
                details_opening_column_ = false;
                ClearDetailsSelection();
                RenderLatest();
            } else if (details_hit.target == details::Target::Name) {
                details_view_ = details::NextView(details_view_);
                RenderLatest();
            } else if (details_hit.target == details::Target::Action) {
                PressDetailsControl();
            } else if (details_hit.target == details::Target::Row) {
                // A row selects its process, as in Task Manager: the selected
                // row pressed again stays selected, so a double-click still
                // shows its directory, and the space under the rows clears.
                if (!pressed_selection) {
                    ClearDetailsSelection();
                } else if (!details_selected_ || *details_selected_ != *pressed_selection) {
                    ClearDetailsSelection();
                    details_selected_ = std::move(pressed_selection);
                }
                RenderLatest();
            } else {
                LeaveDetails(true);
            }
        } else if (host_view_click) {
            if (host_view_hit.target == host_view::Target::Back) {
                LeaveHostView(true);
            } else if (host_view_peer_ && !hosts_.all.empty()) {
                const std::size_t count = hosts_.all.size();
                const std::size_t at = host_view::IndexOf(hosts_.all, *host_view_peer_);
                std::size_t next = at;
                if (host_view_hit.target == host_view::Target::Previous) {
                    next = host_view::Step(at, count, false);
                } else if (host_view_hit.target == host_view::Target::Next) {
                    next = host_view::Step(at, count, true);
                } else if (host_view_hit.chip < count) {
                    next = host_view_hit.chip;
                }
                host_view_peer_ = hosts_.all[next].peer;
                RenderLatest();
            }
        } else if (details_button_click) {
            // The button opens Details on GPU, the dashboard's own subject,
            // and closes it again when it is open. Over the Host View it
            // opens Details in its place.
            if (details_record_) {
                LeaveDetails(true);
            } else {
                OpenDetails(topapp::Column::Gpu);
            }
        } else if (fold_click) {
            ToggleTiny();
        } else if (overlay_click) {
            // The window never takes the foreground, so the program in front
            // is still the one the hotkey would act on. Not while it is being
            // attached: the turning O is not a button.
            if (overlay_mark_ != OverlayMark::Installing) PostMessageW(kOverlayPressMessage);
        } else if (lock_click) {
            SetCompactLocked(!compact_locked_);
            RenderLatest();
        } else if (toggle) {
            ToggleCollapsed();
        }
        return 0;
    }

    // Capture loss or cancellation ends every gesture and changes nothing. A
    // drag abandoned this way must leave the arrangement exactly as it was.
    drag_from_ = -1;
    lock_gesture_.Cancel();
    toggle_gesture_.Cancel();
    fold_gesture_.Cancel();
    details_gesture_.Cancel();
    details_button_gesture_.Cancel();
    details_pressed_ = {};
    details_press_selection_.reset();
    host_view_gesture_.Cancel();
    host_view_pressed_ = {};
    EndDragImage();
    EndAction();
    if (message == WM_CANCELMODE && ::GetCapture() == input_window)
        ::ReleaseCapture();
    return 0;
}

void OsdOverlay::ToggleCollapsed() noexcept {
    // Details belongs to the expanded view: collapsing leaves it, and the
    // next expand shows the lanes or cards again. Opened from a cell, that is
    // also the way back to the cells. The Host View likewise.
    ForgetDetails();
    ForgetHostView();
    SwitchShape();
    RenderLatest();
}

void OsdOverlay::SwitchShape() noexcept {
    // The expanded view has no cells, so an indicator pinned to one would be
    // left floating over a lane.
    EndAction();
    // The chevron stays where the reader clicked it; see
    // placement::ToggleKeepingButton.
    const POINT here = Position();
    const int width_before = CurrentLayout().width;
    positions_.For(collapsed_) = here;
    collapsed_ = !collapsed_;
    const auto layout = CurrentLayout();
    POINT next = placement::ToggleKeepingButton(here, width_before, layout.width);
    (void)FitToWorkArea(next, layout);
    ApplyPosition(next, layout);
    positions_.For(collapsed_) = next;
}

void OsdOverlay::ToggleTiny() noexcept {
    if (!collapsed_) return;
    // Tiny has no cells, so an indicator pinned to one would be left over a
    // bar; the drag image has nothing to carry.
    EndAction();
    EndDragImage();
    RECT before{};
    if (GetWindowRect(&before) == FALSE) return;
    const Layout layout_before = CurrentLayout();
    tiny_ = !tiny_;
    const Layout layout = CurrentLayout();
    // The top-right corner stays where it was, as it does when the chevron
    // switches shape: the window folds towards its header, not towards the
    // control that was pressed (owner, 2026-10-18).
    POINT next = placement::ToggleKeepingButton({before.left, before.top}, layout_before.width,
                                                layout.width);
    // Kept on the screen it is on. Unfolding from a left edge would otherwise
    // put the new corner on the neighbouring screen, and fitting decides the
    // screen by that corner.
    MONITORINFO info{sizeof(info)};
    if (GetMonitorInfoW(MonitorFromRect(&before, MONITOR_DEFAULTTONEAREST), &info) != FALSE) {
        const RECT& bounds = info.rcMonitor;
        next.x =
            std::clamp(next.x, bounds.left, std::max(bounds.left, bounds.right - layout.width));
        next.y =
            std::clamp(next.y, bounds.top, std::max(bounds.top, bounds.bottom - layout.height));
    }
    (void)FitToWorkArea(next, layout);
    ApplyPosition(next, layout);
    positions_.For(true) = next;
    RenderLatest();
}

void OsdOverlay::SetHostsEnabled(const bool enabled) noexcept {
    if (hosts_enabled_ == enabled) return;
    hosts_enabled_ = enabled;
    if (m_hWnd == nullptr) return;
    // Without the record there is no host to show.
    if (!enabled) LeaveHostView(false);
    // The arrangement gains or loses a cell, and the expanded view a lane.
    const POINT position = Position();
    const auto layout = CurrentLayout();
    POINT next = position;
    (void)FitToWorkArea(next, layout);
    ApplyPosition(next, layout);
    RenderLatest();
}

void OsdOverlay::SetHosts(osd_hosts::View view) noexcept {
    if (hosts_ == view) return;
    // Every paired host's page changes each second; the record only shows
    // four, so only they, or an open page, ask for a frame.
    const bool drawn =
        ShowsHostView() || !(hosts_.shown == view.shown) || hosts_.paired != view.paired;
    try {
        hosts_ = std::move(view);
    } catch (...) {
        return;
    }
    // The last pair removed: nothing left to page through.
    if (host_view_peer_ && hosts_.all.empty()) {
        LeaveHostView(true);
        return;
    }
    if (hosts_enabled_ && drawn) RequestRefresh();
}

#ifdef GTG_FEATURE_CKP
void OsdOverlay::SetWork(details::WorkView view) noexcept {
    if (work_ == view) return;
    try {
        work_ = std::move(view);
    } catch (...) {
        return;
    }
    if (work_hover_ >= static_cast<int>(work_.lines.size())) work_hover_ = -1;
    if (ShowsDetails()) RequestRefresh();
}
#endif

void OsdOverlay::OpenDetails(const topapp::Column column) noexcept {
    if (collapsed_) return;
    // The Host View gives way, and a shape it borrowed is Details' to give
    // back.
    if (host_view_peer_) {
        const bool borrowed = host_view_from_compact_;
        ForgetHostView();
        details_from_compact_ = borrowed;
    }
    details_record_ = details::OpeningColumn(column, details_available_);
    details_opening_column_ = true;
    // A table left from an earlier opening describes another moment.
    details_.reset();
    details_gesture_.Cancel();
    details_pressed_ = {};
    details_press_selection_.reset();
    ClearDetailsSelection();
    details_view_ = details::NameView::Name;
    details_hover_ = -1;
#ifdef GTG_FEATURE_CKP
    work_hover_ = -1;
#endif
    RenderLatest();
}

void OsdOverlay::OpenDetailsFromCompact(const topapp::Column column) noexcept {
    if (!collapsed_) {
        OpenDetails(column);
        return;
    }
    // Expanded with the chevron kept in place, as the chevron would; one
    // frame is drawn, and it is already Details.
    ForgetDetails();
    SwitchShape();
    OpenDetails(column);
    details_from_compact_ = true;
}

void OsdOverlay::LeaveDetails(const bool draw) noexcept {
    if (!details_record_) return;
    // An indicator standing over Details' action would be left over a lane.
    if (DetailsActionRunning()) EndAction();
    const bool back_to_compact = details_from_compact_;
    ForgetDetails();
    if (back_to_compact && !collapsed_) SwitchShape();
    if (draw) RenderLatest();
}

void OsdOverlay::ForgetDetails() noexcept {
    details_record_.reset();
    details_.reset();
    details_gesture_.Cancel();
    details_pressed_ = {};
    details_press_selection_.reset();
    ClearDetailsSelection();
    details_from_compact_ = false;
    details_view_ = details::NameView::Name;
    details_hover_ = -1;
#ifdef GTG_FEATURE_CKP
    work_hover_ = -1;
#endif
    details_opening_column_ = false;
}

void OsdOverlay::OpenHostView(const std::uint64_t peer) noexcept {
    if (collapsed_) return;
    // Details gives way, and a shape it borrowed is the Host View's to give
    // back.
    if (details_record_) {
        if (DetailsActionRunning()) EndAction();
        const bool borrowed = details_from_compact_;
        ForgetDetails();
        host_view_from_compact_ = borrowed;
    }
    host_view_peer_ = peer;
    host_view_gesture_.Cancel();
    host_view_pressed_ = {};
    RenderLatest();
}

void OsdOverlay::OpenHostViewFromCompact(const std::uint64_t peer) noexcept {
    if (!collapsed_) {
        OpenHostView(peer);
        return;
    }
    // As Details does: expanded with the chevron kept in place, one frame.
    ForgetHostView();
    SwitchShape();
    OpenHostView(peer);
    host_view_from_compact_ = true;
}

void OsdOverlay::LeaveHostView(const bool draw) noexcept {
    if (!host_view_peer_) return;
    const bool back_to_compact = host_view_from_compact_;
    ForgetHostView();
    if (back_to_compact && !collapsed_) SwitchShape();
    if (draw) RenderLatest();
}

void OsdOverlay::ForgetHostView() noexcept {
    host_view_peer_.reset();
    host_view_from_compact_ = false;
    host_view_gesture_.Cancel();
    host_view_pressed_ = {};
}

std::optional<std::uint64_t> OsdOverlay::HostViewPeerAt(const POINT point) const {
    const Layout layout = CurrentLayout();
    const float s = layout.scale;
    const float width = static_cast<float>(layout.width) / s;
    const float height = static_cast<float>(layout.height) / s;
    const float x = static_cast<float>(point.x) / s;
    const float y = static_cast<float>(point.y) / s;
    const auto placed = CurrentPlacement();
    int slot = -1;
    for (int i = 0; i < placed.count; ++i) {
        if (placed.cells[static_cast<std::size_t>(i)] == compact::Metric::Hosts) slot = i;
    }
    const std::size_t shown = std::min(hosts_.shown.size(), peer::kShownHosts);
    std::optional<std::size_t> index;
    if (slot >= 0 && collapsed_) {
        const auto grid = compact::MakeCellGrid(layout.columns, layout.width, s);
        const auto origin = compact::CellOriginAt(grid, placed, slot);
        const host_view::Box cell{origin.x / s, origin.y / s, grid.cell_width_dip,
                                  compact::kCellHeightDip};
        index = host_view::PlaceAt(shown, x, y, [&](const std::size_t i) {
            return host_view::CellPlace(cell, shown, i, 1.0F);
        });
    } else if (slot >= 0 && cards_) {
        const compact::CardBox box = compact::CardAt(slot, placed.count, width, height);
        const host_view::Box card{box.x, box.y, box.width, box.height};
        const bool wide = box.width > width / 2.0F;
        index = host_view::PlaceAt(shown, x, y, [&](const std::size_t i) {
            return host_view::CardPlace(card, wide, shown, i, 1.0F);
        });
    } else if (slot >= 0 && placed.count > 0) {
        // The lanes as DrawSurface lays them out, and as ExpandedSlotAt reads
        // them.
        const float row_height =
            (height - details::kTopDip) / static_cast<float>(placed.count) - 2.0F;
        const host_view::Box row{details::kMarginDip,
                                 details::kTopDip + static_cast<float>(slot) * (row_height + 2.0F),
                                 width - 2.0F * details::kMarginDip, row_height};
        index = host_view::PlaceAt(
            shown, x, y, [&](const std::size_t i) { return host_view::LanePlace(row, i, 1.0F); });
    }
    if (index) return hosts_.shown[*index].peer;
    return host_view::OpeningPeer(hosts_.all);
}

host_view::Hit OsdOverlay::HostViewHitAt(const POINT point) const noexcept {
    const Layout layout = CurrentLayout();
    const float s = layout.scale;
    const auto geometry =
        host_view::MakeGeometry(static_cast<float>(layout.width) / s,
                                static_cast<float>(layout.height) / s, hosts_.all.size());
    return host_view::HitTest(geometry, static_cast<float>(point.x) / s,
                              static_cast<float>(point.y) / s);
}

void OsdOverlay::ClearDetailsSelection() noexcept {
    details_selected_.reset();
    details_force_offered_ = false;
    details_armed_until_ = 0;
    if (m_hWnd != nullptr) KillTimer(kConfirmTimerId);
}

void OsdOverlay::ReconcileDetailsSelection() noexcept {
    if (!details_selected_ || !details_record_ || !details_) return;
    // A table that lists nothing for the column -- paused, or the column not
    // measured yet -- says nothing about the selection either way.
    const std::uint32_t bit = topapp::Bit(*details_record_);
    if (details_->paused || (details_->available & bit) == 0 || (details_->measured & bit) == 0)
        return;
    try {
        const Layout layout = CurrentLayout();
        const float s = layout.scale;
        const auto geometry = details::MakeGeometry(static_cast<float>(layout.width) / s,
                                                    static_cast<float>(layout.height) / s,
                                                    static_cast<int>(topapp::kDetailsRows));
        const auto listed = details::Listed(&*details_, *details_record_, geometry.rows);
        if (details::PlaceOf(*details_, listed, *details_selected_) < 0) ClearDetailsSelection();
    } catch (...) {
        ClearDetailsSelection();
    }
}

details::Action OsdOverlay::DetailsControl() const noexcept {
    if (!details_record_) return details::Action::None;
    return details::ControlOf(*details_record_, details_selected_.has_value(),
                              details_force_offered_);
}

void OsdOverlay::PressDetailsControl() noexcept {
    const details::Action control = DetailsControl();
    switch (control) {
        case details::Action::Reclaim:
            // The column's own action, as its compact cell would run it on a
            // double-click; the indicator stands over the control.
            BeginReclaim(-1);
            break;
        case details::Action::Latency:
            BeginNetworkProbe(-1);
            break;
        case details::Action::End:
        case details::Action::Force: {
            // One job at a time; the control is drawn muted meanwhile.
            if (end_job_.Busy()) return;
            // Nothing pops up and nothing takes focus: the first press arms
            // the control, a second within endtask::kConfirmMs starts it.
            const std::uint64_t now = GetTickCount64();
            if (details_armed_until_ != 0 && now < details_armed_until_) {
                details_armed_until_ = 0;
                KillTimer(kConfirmTimerId);
                BeginEnd(control == details::Action::Force ? endtask::Mode::Force
                                                           : endtask::Mode::Polite);
            } else {
                details_armed_until_ = now + endtask::kConfirmMs;
                (void)SetTimer(kConfirmTimerId, static_cast<UINT>(endtask::kConfirmMs));
            }
            RenderLatest();
            break;
        }
        case details::Action::None:
            break;
    }
}

int OsdOverlay::DetailsRowAt(const POINT point) const noexcept {
    if (!ShowsDetails()) return -1;
    const Layout layout = CurrentLayout();
    const float s = layout.scale;
    const auto geometry = details::MakeGeometry(static_cast<float>(layout.width) / s,
                                                static_cast<float>(layout.height) / s,
                                                static_cast<int>(topapp::kDetailsRows));
    return details::RowIndexAt(geometry, static_cast<float>(point.x) / s,
                               static_cast<float>(point.y) / s);
}

#ifdef GTG_FEATURE_CKP
int OsdOverlay::DetailsWorkLineAt(const POINT point) const noexcept {
    if (!ShowsDetails() || !work_.present || work_.lines.empty()) return -1;
    const Layout layout = CurrentLayout();
    const float s = layout.scale;
    const auto geometry = details::MakeGeometry(static_cast<float>(layout.width) / s,
                                                static_cast<float>(layout.height) / s,
                                                static_cast<int>(topapp::kDetailsRows));
    const auto block = details::MakeWorkBlock(geometry);
    if (!block) return -1;
    const int index = details::WorkLineIndexAt(*block, static_cast<float>(point.x) / s,
                                               static_cast<float>(point.y) / s);
    return index < static_cast<int>(work_.lines.size()) ? index : -1;
}
#endif

// The table's row listed at `index`, as the painter lists them, or null.
const topapp::DetailsRow* OsdOverlay::ListedDetailsRow(const int index) const noexcept {
    if (index < 0 || !details_record_ || !details_) return nullptr;
    try {
        const auto listed =
            details::Listed(&*details_, *details_record_, static_cast<int>(topapp::kDetailsRows));
        if (static_cast<std::size_t>(index) >= listed.size()) return nullptr;
        return &details_->rows[listed[static_cast<std::size_t>(index)]];
    } catch (...) {
        return nullptr;
    }
}

void OsdOverlay::SetTopAppDetails(const topapp::Details& details) noexcept {
    if (!details_record_) return;
    if (details_ && *details_ == details) return;
    try {
        details_ = details;
    } catch (...) {
        return;
    }
    // A paused sweep's table has no columns and says nothing about them.
    if (!details.paused) {
        details_available_ = details.available;
        if (details_opening_column_)
            details_record_ = details::OpeningColumn(*details_record_, details_available_);
    }
    // A job whose indicator was taken down before it finished still says
    // what became of the selection.
    if (!(busy_indicator_.Active() && active_action_ == CellAction::End)) {
        if (const auto report = end_job_.Take()) ApplyEndReport(*report);
    }
    ReconcileDetailsSelection();
    RequestRefresh();
}

void OsdOverlay::SetTopAppAlerts(const std::uint32_t mask) noexcept {
    if (top_app_alerts_ == mask) return;
    top_app_alerts_ = mask;
    // Only Tiny draws the mask; the cells show the names, which arrive
    // through SetTopApps.
    if (collapsed_ && tiny_) RequestRefresh();
}

LRESULT OsdOverlay::OnDpiChanged(UINT, WPARAM, const LPARAM lparam, BOOL&) {
    const auto* suggested = reinterpret_cast<const RECT*>(lparam);
    POINT next{suggested->left, suggested->top};
    const Layout layout = CurrentLayout();
    (void)FitToWorkArea(next, layout);
    ApplyPosition(next, layout);
    RequestRefresh();
    return 0;
}

LRESULT OsdOverlay::OnDisplayChanged(UINT, WPARAM, LPARAM, BOOL&) {
    // The cell this indicator was pinned over has just moved or changed size,
    // so it would sit over the wrong place, or over nothing.
    EndAction();
    POINT next = Position();
    const Layout layout = CurrentLayout();
    (void)FitToWorkArea(next, layout);
    ApplyPosition(next, layout);
    RequestRefresh();
    return 0;
}

LRESULT OsdOverlay::OnSessionChanged(UINT, const WPARAM event, LPARAM, BOOL&) {
    if (event == WTS_SESSION_LOCK) {
        session_locked_ = true;
        EndAction();
        (void)logging::TryInfo(L"Windows session locked; OSD remains registered");
    } else if (event == WTS_SESSION_UNLOCK) {
        session_locked_ = false;
        (void)logging::TryInfo(L"Windows session unlocked");
        ScheduleTopmostRepair(L"session unlock");
    }
    return 0;
}

LRESULT OsdOverlay::OnPowerBroadcast(UINT, const WPARAM event,
                                     const LPARAM data, BOOL&) {
    if (event == PBT_APMRESUMEAUTOMATIC) {
        (void)logging::TryInfo(L"System automatic resume received");
        ScheduleTopmostRepair(L"system resume");
        return TRUE;
    }
    if (event != PBT_POWERSETTINGCHANGE || data == 0) return TRUE;

    const auto* setting = reinterpret_cast<const POWERBROADCAST_SETTING*>(data);
    if (!IsEqualGUID(setting->PowerSetting, kSessionDisplayStatusGuid) ||
        setting->DataLength < sizeof(DWORD)) {
        return TRUE;
    }

    DWORD next_status{};
    std::memcpy(&next_status, setting->Data, sizeof(next_status));
    const std::optional<DWORD> previous_status = display_status_;
    display_status_ = next_status;
    const wchar_t* description = L"unknown";
    if (next_status == kDisplayOff) description = L"off";
    if (next_status == kDisplayOn) description = L"on";
    if (next_status == kDisplayDimmed) description = L"dimmed";
    (void)logging::TryInfo(std::format(
        L"Session display status -> {} ({})", description, next_status));

    if (next_status == kDisplayOn &&
        (!previous_status || *previous_status != kDisplayOn)) {
        ScheduleTopmostRepair(L"session display on");
    }
    return TRUE;
}

LRESULT OsdOverlay::OnEnterSizeMove(UINT, WPARAM, LPARAM, BOOL&) {
    // The turning O is a separate popup and would be left behind.
    if (overlay_mark_ == OverlayMark::Installing && busy_indicator_.Active() &&
        active_action_ == CellAction::None) {
        busy_indicator_.End();
    }
    BeginMove(m_hWnd);
    if (Visible()) RenderLatest();  // the outline lights up for the move
    return 0;
}

void OsdOverlay::BeginMove(const HWND moving) noexcept {
    RECT bounds{};
    POINT cursor{};
    if (::GetWindowRect(moving, &bounds) == FALSE || ::GetCursorPos(&cursor) == FALSE) {
        move_grab_.reset();
        return;
    }
    move_grab_ = POINT{cursor.x - bounds.left, cursor.y - bounds.top};
}

LRESULT OsdOverlay::OnMoving(UINT, WPARAM, const LPARAM lparam, BOOL&) {
    auto* proposed = reinterpret_cast<RECT*>(lparam);
    SnapMoving(*proposed, proposed->bottom - proposed->top);
    return TRUE;
}

void OsdOverlay::SnapMoving(RECT& proposed, const int body_height) const noexcept {
    // Rebuild the rectangle from the cursor first, so every snap starts from
    // where the reader is pointing and not from where the last snap left the
    // window. Without a grab (no WM_ENTERSIZEMOVE seen) nothing is snapped:
    // snapping the loop's own rectangle is the defect this replaced.
    POINT cursor{};
    if (!move_grab_ || GetCursorPos(&cursor) == FALSE) return;
    proposed = placement::FromCursor(
        cursor, *move_grab_,
        SIZE{proposed.right - proposed.left, proposed.bottom - proposed.top});
    // Shift held places the window freely: the usual way out of a magnet,
    // for a reader who wants it a few pixels off an edge.
    if (GetKeyState(VK_SHIFT) < 0) return;
    std::vector<RECT> areas;
    EnumDisplayMonitors(nullptr, nullptr,
        [](HMONITOR monitor, HDC, LPRECT, const LPARAM context) -> BOOL {
            MONITORINFO info{sizeof(info)};
            if (GetMonitorInfoW(monitor, &info) != FALSE) {
                // Both: the work area's edges (the taskbar's top) and the
                // screen's own edges, so either can be chosen.
                auto* list = reinterpret_cast<std::vector<RECT>*>(context);
                list->push_back(info.rcWork);
                list->push_back(info.rcMonitor);
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&areas));
    const RECT body{proposed.left, proposed.top, proposed.right,
                    proposed.top + body_height};
    const unsigned dpi = CurrentDpi();
    const int threshold = MulDiv(placement::kSnapDistanceDip,
                                 static_cast<int>(dpi == 0 ? 96U : dpi), 96);
    const RECT snapped = placement::Snap(body, areas, threshold);
    OffsetRect(&proposed, snapped.left - body.left, snapped.top - body.top);
}

placement::ModePositions OsdOverlay::Positions() const noexcept {
    placement::ModePositions result = positions_;
    if (m_hWnd != nullptr) result.For(collapsed_) = Position();
    return result;
}

LRESULT OsdOverlay::OnExitSizeMove(UINT, WPARAM, LPARAM, BOOL&) {
    move_grab_.reset();
    SynchronizeDragHandleToOverlay();
    if (Visible()) RenderLatest();
    return 0;
}

LRESULT OsdOverlay::OnRefreshTimer(UINT, const WPARAM timer_id, LPARAM, BOOL&) {
    if (timer_id == kRefreshTimerId) {
        refresh_pending_ = false;
        UpdateHeaderIdle(GetTickCount64());
        RenderLatest();
        CheckZOrder();
        return 0;
    }
    if (timer_id == kTopmostRepairTimerId) {
        KillTimer(kTopmostRepairTimerId);
        RepairTopmost();
    }
    if (timer_id == kMarqueeTimerId) RenderMarqueeFrame();
    return 0;
}

LRESULT OsdOverlay::OnEraseBackground(UINT, WPARAM, LPARAM, BOOL&) { return 1; }

void OsdOverlay::RenderLatest() noexcept {
    if (!Visible()) return;
    try {
        const bool success = Render();
        const auto now = GetTickCount64();
        if (!success && (!render_failed_ || now - last_render_error_ms_ >= 60'000)) {
            (void)logging::TryWarning(std::format(
                L"OSD render failed hwnd={} win32_error={}; prior frame retained where available",
                reinterpret_cast<std::uintptr_t>(m_hWnd), render_error_));
            last_render_error_ms_ = now;
        } else if (success && render_failed_) {
            (void)logging::TryInfo(L"OSD rendering recovered");
        }
        render_failed_ = !success;
    } catch (...) {
        // Rendering is observational and must never escape into protection processing.
    }
}

void OsdOverlay::CheckZOrder() noexcept {
    try {
    const auto now = GetTickCount64();
    if (now < next_zorder_check_ms_) return;
    next_zorder_check_ms_ = now + 3'000;
    if (!Visible() || session_locked_ ||
        (display_status_ && *display_status_ == kDisplayOff)) {
        previous_obstruction_ = nullptr;
        return;
    }
    // Never promote over the secure desktop or when composition cannot tell
    // us whether a window belongs to the currently presented desktop.
    HDESK desktop = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    if (!desktop) return;
    wchar_t input_name[128]{}, our_name[128]{};
    DWORD bytes = 0;
    const bool interactive = GetUserObjectInformationW(desktop, UOI_NAME,
        input_name, sizeof(input_name), &bytes) &&
        GetUserObjectInformationW(GetThreadDesktop(GetCurrentThreadId()), UOI_NAME,
            our_name, sizeof(our_name), &bytes) && wcscmp(input_name, our_name) == 0;
    CloseDesktop(desktop);
    if (!interactive) return;
    DWORD cloaked = 0;
    if (FAILED(DwmGetWindowAttribute(m_hWnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) ||
        cloaked != 0) return;
    RECT ours{};
    if (!GetWindowRect(&ours)) return;
    HWND obstruction = nullptr;
    HWND window = ::GetWindow(m_hWnd, GW_HWNDPREV);
    for (int inspected = 0; window && inspected < 128; ++inspected) {
        const HWND next = ::GetWindow(window, GW_HWNDPREV);
        // Our own drag image is topmost by design; without this it would look
        // like a legitimate overlay and silently suspend the watchdog.
        if (window != drag_handle_.m_hWnd && window != drag_image_.m_hWnd &&
            ::IsWindowVisible(window) && !::IsIconic(window)) {
            RECT other{}, overlap{};
            DWORD window_cloaked = 0;
            if (::GetWindowRect(window, &other) && IntersectRect(&overlap, &ours, &other) &&
                SUCCEEDED(DwmGetWindowAttribute(window, DWMWA_CLOAKED,
                    &window_cloaked, sizeof(window_cloaked))) && window_cloaked == 0) {
                // A legitimate TOPMOST overlay/menu takes precedence. Avoid
                // an arms race even if an ordinary obstruction also exists.
                if ((::GetWindowLongPtrW(window, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0) {
                    previous_obstruction_ = nullptr;
                    return;
                }
                if (!obstruction) obstruction = window;
            }
        }
        window = next;
    }
    const bool confirmed = obstruction && obstruction == previous_obstruction_;
    previous_obstruction_ = obstruction;
    if (!confirmed || now - last_zorder_repair_ms_ < 30'000) return;
    last_zorder_repair_ms_ = now;
    const auto before_style = ::GetWindowLongPtrW(m_hWnd, GWL_EXSTYLE);
    DWORD owner = 0;
    ::GetWindowThreadProcessId(obstruction, &owner);
    const bool repaired = SetWindowPos(HWND_TOPMOST, 0, 0, 0, 0,
        SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_NOSENDCHANGING) != FALSE;
    const DWORD error = repaired ? ERROR_SUCCESS : GetLastError();
    if (repaired) SynchronizeDragHandleToOverlay();
    (void)logging::TryWarning(std::format(
        L"OSD Z-order anomaly: hwnd={} ex_style={} obstruction={} pid={} reasserted={} error={}",
        reinterpret_cast<std::uintptr_t>(m_hWnd), before_style,
        reinterpret_cast<std::uintptr_t>(obstruction), owner, repaired, error));
    previous_obstruction_ = nullptr;
    } catch (...) {
        // Diagnostics/repair must not terminate protection on allocation failure.
    }
}

void OsdOverlay::ScheduleTopmostRepair(const std::wstring_view reason) noexcept {
    if (!Visible()) {
        (void)logging::TryInfo(std::format(
            L"OSD topmost repair skipped while hidden; reason={}", reason));
        return;
    }

    topmost_repair_reason_.assign(reason);
    topmost_repair_passes_remaining_ = 2;
    KillTimer(kTopmostRepairTimerId);
    if (SetTimer(kTopmostRepairTimerId, kInitialTopmostRepairDelayMs) == 0) {
        topmost_repair_passes_remaining_ = 0;
        (void)logging::TryWarning(std::format(
            L"OSD topmost repair timer failed; reason={} error={}",
            topmost_repair_reason_, GetLastError()));
        return;
    }
    (void)logging::TryInfo(std::format(
        L"OSD topmost repair scheduled; reason={} passes=2",
        topmost_repair_reason_));
}

void OsdOverlay::RepairTopmost() noexcept {
    if (topmost_repair_passes_remaining_ == 0) return;
    const unsigned int pass = 3U - topmost_repair_passes_remaining_;
    if (!Visible()) {
        topmost_repair_passes_remaining_ = 0;
        (void)logging::TryInfo(std::format(
            L"OSD topmost repair cancelled while hidden; reason={}",
            topmost_repair_reason_));
        return;
    }

    POINT next = Position();
    const Layout layout = CurrentLayout();
    const bool placement_repaired = FitToWorkArea(next, layout);
    const bool rendered = Render();
    const BOOL overlay_promoted = SetWindowPos(
        HWND_TOPMOST, next.x, next.y, layout.width, layout.height,
        SWP_NOACTIVATE | SWP_SHOWWINDOW);
    BOOL drag_promoted = TRUE;
    if (drag_handle_.m_hWnd != nullptr) {
        drag_promoted = drag_handle_.SetWindowPos(
            HWND_TOPMOST, next.x, next.y, layout.width, layout.drag_height,
            SWP_NOACTIVATE | SWP_SHOWWINDOW);
    }

    (void)logging::TryInfo(std::format(
        L"OSD topmost repair pass {}/2; reason={} rendered={} overlay={} drag={} placement_repaired={}",
        pass, topmost_repair_reason_, rendered, overlay_promoted != FALSE,
        drag_promoted != FALSE, placement_repaired));

    --topmost_repair_passes_remaining_;
    if (topmost_repair_passes_remaining_ != 0) {
        if (SetTimer(kTopmostRepairTimerId, kFollowupTopmostRepairDelayMs) == 0) {
            topmost_repair_passes_remaining_ = 0;
            (void)logging::TryWarning(std::format(
                L"OSD follow-up topmost repair timer failed; reason={} error={}",
                topmost_repair_reason_, GetLastError()));
        }
    } else {
        topmost_repair_reason_.clear();
    }
}

bool OsdOverlay::RenderToBitmap(const float scale,
                                const int available_width_dip,
                                const int available_height_dip,
                                const std::uint64_t now_ms,
                                const AlphaMode alpha,
                                Bitmap& out) const noexcept {
    try {
        const Layout layout = MakeLayout(scale, available_width_dip,
                                         available_height_dip);
        if (layout.width <= 0 || layout.height <= 0) return false;

        // A standalone GDI+ bitmap rather than a DIB section in a memory DC:
        // there is no window here, so there is no HDC to need and no pair of
        // handles to leak.
        //
        // Always drawn premultiplied, whatever the caller asked for, because
        // that is what the desktop path draws into -- so these pixels are the
        // same pixels, not merely similar ones. The conversion below is one
        // pass and costs nothing at this cadence.
        Gdiplus::Bitmap surface(layout.width, layout.height,
                                PixelFormat32bppPARGB);
        if (surface.GetLastStatus() != Gdiplus::Ok) return false;
        Gdiplus::Graphics graphics(&surface);
        if (graphics.GetLastStatus() != Gdiplus::Ok) return false;
        graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        graphics.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);
        graphics.Clear(Gdiplus::Color(0, 0, 0, 0));

        // A game cannot click the header, so its copy always shows the
        // clock. Only the header differs from
        // the desktop window's pixels.
        DrawSurface(graphics, layout, now_ms, HeaderMode::GameClock);

        // The indicator, into the same surface. On the desktop it is a second
        // window laid over the cell; here there is only one surface, so it is
        // translated to the cell instead. DrawInto deliberately does not
        // clear, which is what makes that legal.
        if (busy_indicator_.Active() && action_slot_ >= 0) {
            const auto grid = compact::MakeCellGrid(layout.columns, layout.width,
                                                    layout.scale);
            const auto placed = CurrentPlacement();
            const auto origin = compact::CellOriginAt(grid, placed, action_slot_);
            const int cell_w = compact::ToPixels(grid.cell_width_dip, layout.scale);
            const int cell_h = compact::ToPixels(compact::kCellHeightDip,
                                                 layout.scale);
            const Gdiplus::GraphicsState state = graphics.Save();
            graphics.TranslateTransform(origin.x, origin.y);
            busy_indicator_.DrawInto(graphics, cell_w, cell_h);
            graphics.Restore(state);
        }
        graphics.Flush(Gdiplus::FlushIntentionSync);

        Gdiplus::Rect region(0, 0, layout.width, layout.height);
        Gdiplus::BitmapData data{};
        if (surface.LockBits(&region, Gdiplus::ImageLockModeRead,
                             PixelFormat32bppPARGB, &data) != Gdiplus::Ok) {
            return false;
        }
        out.width = layout.width;
        out.height = layout.height;
        out.scale = layout.scale;
        const std::size_t stride = static_cast<std::size_t>(layout.width) * 4;
        out.pixels.resize(stride * static_cast<std::size_t>(layout.height));
        for (int y = 0; y < layout.height; ++y) {
            const auto* row = static_cast<const std::uint8_t*>(data.Scan0) +
                              static_cast<std::ptrdiff_t>(y) * data.Stride;
            std::memcpy(out.pixels.data() + stride * static_cast<std::size_t>(y),
                        row, stride);
        }
        (void)surface.UnlockBits(&data);

        if (alpha == AlphaMode::Straight) {
            // Premultiplied to straight: divide the colour back out. Zero
            // alpha stays zero on every channel -- there is no colour to
            // recover there, and inventing one shows as a fringe.
            for (std::size_t i = 0; i + 3 < out.pixels.size(); i += 4) {
                const std::uint32_t a = out.pixels[i + 3];
                if (a == 0 || a == 255) continue;
                for (int c = 0; c < 3; ++c) {
                    out.pixels[i + static_cast<std::size_t>(c)] =
                        static_cast<std::uint8_t>(
                            std::min<std::uint32_t>(
                                255U, (out.pixels[i + static_cast<std::size_t>(c)] *
                                       255U + a / 2) / a));
                }
            }
        }
        return true;
    } catch (...) {
        return false;
    }
}

OsdOverlay::Layout OsdOverlay::CurrentLayout() const noexcept {
    const HWND dpi_window = m_hWnd != nullptr ? m_hWnd : drag_handle_.m_hWnd;
    const UINT dpi = dpi_window == nullptr ? 96U : GetDpiForWindow(dpi_window);
    // The one place the OSD's scale is decided. It gained an input rather than
    // a second code path: with nothing stored this is exactly dpi / 96, which
    // is what it always was.
    const float scale = settings::EffectiveOsdScale(scale_percent_, dpi);
    // Rounded, not truncated. MulDiv -- which this replaced -- rounds to
    // nearest, and at 175 % a truncating conversion is a pixel short of it on
    // any odd dimension. That one pixel is the difference between an upgraded
    // install drawing identically and drawing almost identically.
    int work_width_dip = 1920;
    int work_height_dip = 1080;
    const HMONITOR monitor = dpi_window == nullptr ? nullptr :
        MonitorFromWindow(dpi_window, MONITOR_DEFAULTTONEAREST);
    MONITORINFO info{sizeof(info)};
    if (monitor != nullptr && GetMonitorInfoW(monitor, &info) != FALSE) {
        // In DIP at the scale the OSD actually draws at, so a reader who
        // doubles the size gets an arrangement chosen for a dashboard that is
        // twice as wide -- not one chosen for the old width and then drawn
        // too big for the screen.
        work_width_dip =
            compact::ToDip(info.rcWork.right - info.rcWork.left, scale);
        work_height_dip =
            compact::ToDip(info.rcWork.bottom - info.rcWork.top, scale);
    }
    return MakeLayout(scale, work_width_dip, work_height_dip);
}

// The arithmetic, with no window, no monitor and no DPI call in it.
//
// Separated because an in-game output has none of those: its scale is the
// game's, and its available space is the swapchain rather than a work area.
// CurrentLayout is now the window-backed caller that finds those two numbers;
// this turns them into a layout.
OsdOverlay::Layout OsdOverlay::MakeLayout(const float scale,
                                          const int available_width_dip,
                                          const int available_height_dip) const noexcept {
    // Tiny is one size whatever the records: that is what it is for.
    const auto footprint =
        collapsed_ && tiny_ ? tiny::Footprint()
                            : compact::ChooseFootprint(collapsed_, CurrentPlacement(),
                                                       available_width_dip, available_height_dip);
    return {compact::ToPixels(static_cast<float>(footprint.width), scale),
            compact::ToPixels(static_cast<float>(footprint.height), scale),
            compact::ToPixels(static_cast<float>(kDragHeightDip), scale),
            scale, footprint.columns, footprint.rows};
}

bool OsdOverlay::FitToWorkArea(POINT& point, const Layout& layout) const noexcept {
    RECT proposed{point.x, point.y, point.x + layout.width, point.y + layout.height};
    const bool repaired = MonitorFromRect(&proposed, MONITOR_DEFAULTTONULL) == nullptr;
    // The monitor is decided by where the window already is, not by where a
    // resize would spill it to.
    //
    // MonitorFromRect answers with the monitor the rectangle overlaps most.
    // Expanding an 84-dip column docked on a right edge widens the proposed
    // rectangle across the neighbouring screen, which then wins that test, and
    // the clamp below pins the window to *its* left edge. To the reader the
    // overlay vanishes and reappears on another screen -- it reads as losing
    // the window, not as a repair.
    //
    // The anchor cannot move the window between screens, so expanding keeps it
    // where it was and slides it left only as far as fitting requires.
    HMONITOR monitor = MonitorFromPoint(point, MONITOR_DEFAULTTONULL);
    if (monitor == nullptr) monitor = MonitorFromRect(&proposed, MONITOR_DEFAULTTONEAREST);
    MONITORINFO info{sizeof(info)};
    if (monitor == nullptr || GetMonitorInfoW(monitor, &info) == FALSE) return repaired;

    // The monitor's bounds, not its work area. The reader can snap the OSD to
    // the screen's own edge, over the taskbar (owner, 2026-10-05); clamping
    // to the work area would push it back up on the next restart or display
    // change. The bounds still keep every pixel on a screen, which is what
    // this repair is for.
    const RECT& bounds = info.rcMonitor;
    point.x = std::clamp(point.x, bounds.left,
                         std::max(bounds.left, bounds.right - layout.width));
    point.y = std::clamp(point.y, bounds.top,
                         std::max(bounds.top, bounds.bottom - layout.height));
    return repaired || point.x != proposed.left || point.y != proposed.top;
}

void OsdOverlay::ApplyPosition(const POINT point, const Layout& layout) noexcept {
    if (m_hWnd == nullptr) return;
    synchronizing_position_ = true;
    SetWindowPos(HWND_TOPMOST, point.x, point.y, layout.width, layout.height,
                 SWP_NOACTIVATE | (Visible() ? SWP_SHOWWINDOW : 0));
    if (drag_handle_.m_hWnd != nullptr) {
        drag_handle_.SetWindowPos(HWND_TOPMOST, point.x, point.y,
            layout.width, layout.drag_height,
            SWP_NOACTIVATE | (Visible() ? SWP_SHOWWINDOW : 0));
    }
    synchronizing_position_ = false;
}

void OsdOverlay::SynchronizeDragHandleToOverlay() noexcept {
    if (m_hWnd == nullptr || drag_handle_.m_hWnd == nullptr) return;
    RECT bounds{};
    GetWindowRect(&bounds);
    const Layout layout = CurrentLayout();
    synchronizing_position_ = true;
    drag_handle_.SetWindowPos(HWND_TOPMOST, bounds.left, bounds.top,
        layout.width, layout.drag_height,
        SWP_NOACTIVATE | (Visible() ? SWP_SHOWWINDOW : 0));
    synchronizing_position_ = false;
}

void OsdOverlay::HandleDragMove(const int x, const int y) noexcept {
    if (synchronizing_position_ || m_hWnd == nullptr) return;
    // Preserve the established Z-order. Promoting the painted OSD above the
    // drag popup would let the next drag move only one of the two HWNDs.
    SetWindowPos(nullptr, x, y, 0, 0,
                 SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOZORDER |
                     (Visible() ? SWP_SHOWWINDOW : 0));
}

void OsdOverlay::HandleDragEnd() noexcept {
    move_grab_.reset();
    SynchronizeDragHandleToOverlay();
}

// Telemetry freshness is a state machine with side effects -- it logs each
// transition and starts the three-second "recovered" banner -- and it used to
// live inside the drawing. With one output that was merely untidy. With two it
// would be a defect: producing a bitmap for a game would write to the log and
// advance a transition that the desktop had not seen yet, and which output
// noticed a change first would depend on their cadences.
//
// So the drawing reads this state and this advances it, once per refresh.
void OsdOverlay::UpdateFreshness(const std::uint64_t now_ms) noexcept {
    static const std::deque<telemetry::Sample> empty;
    const auto& samples = history_ == nullptr ? empty : history_->Samples();
    const telemetry::Freshness freshness =
        telemetry::EvaluateFreshness(samples, now_ms);
    const telemetry::FreshnessState previous = freshness_.state;
    // Kept, so the drawing reads it instead of deriving it again. That matters
    // more than it looks: EvaluateFreshness walks the history backwards until
    // it finds a sample carrying GPU data, so when nothing does -- which is
    // exactly when the card has stopped answering -- it scans the whole hour,
    // up to 18,000 samples. Deriving it per output would multiply that by the
    // number of outputs, in the failure path.
    //
    // It also makes every output agree: one evaluation, one clock reading, one
    // answer, however many surfaces are drawn from it.
    freshness_ = freshness;
    if (freshness.state == previous) return;
    if (freshness.state == telemetry::FreshnessState::Fresh &&
        (previous == telemetry::FreshnessState::Delayed ||
         previous == telemetry::FreshnessState::Unavailable)) {
        recovered_until_ms_ = now_ms + 3'000;
        (void)logging::TryInfo(L"OSD presentation telemetry recovered");
    } else if (freshness.state == telemetry::FreshnessState::Delayed) {
        (void)logging::TryWarning(std::format(
            L"OSD presentation telemetry delayed; age_ms={}", freshness.age_ms));
    } else if (freshness.state == telemetry::FreshnessState::Unavailable) {
        (void)logging::TryWarning(std::format(
            L"OSD presentation telemetry unavailable; age_ms={}", freshness.age_ms));
    }
}

// The dashboard, drawn. Nothing about a window, a device context or a
// present is in here: the body moved unchanged from Render(), which was
// verified before the move by grepping it for m_hWnd, the DCs, the bitmap
// and GetWindowRect and finding none of them.
//
// `const` is not decoration. It is the check that the move was clean --
// these lines read nineteen members and write none, so if this ever fails
// to compile const, something was moved into it that should not have been.
void OsdOverlay::NotePointer() noexcept {
    last_pointer_ms_ = GetTickCount64();
    if (!header_idle_) return;
    header_idle_ = false;
    RenderLatest();
}

void OsdOverlay::UpdateHeaderIdle(const std::uint64_t now_ms) noexcept {
    bool present = false;
    POINT cursor{};
    RECT bounds{};
    if (m_hWnd != nullptr && ::GetCursorPos(&cursor) != FALSE &&
        GetWindowRect(&bounds) != FALSE) {
        present = ::PtInRect(&bounds, cursor) != FALSE;
    }
    // A drag in progress is the pointer being here, wherever it has wandered.
    const HWND capture = ::GetCapture();
    if (move_grab_ || drag_from_ >= 0 ||
        (capture != nullptr && (capture == m_hWnd || capture == drag_handle_.m_hWnd))) {
        present = true;
    }
    if (present) {
        last_pointer_ms_ = now_ms;
        awake_after_overlay_ = false;  // visited: the ordinary rule resumes
    } else {
        // No WM_MOUSELEAVE is tracked: the pointer gone, the footer is the
        // table's again from this tick's render.
        details_hover_ = -1;
    }
    header_idle_ = !awake_after_overlay_ &&
                   compact::HeaderIdle(present, Arrangeable(), now_ms, last_pointer_ms_);
}

// ---------------------------------------------------------------------------
// The Hosts record: paired GTGs, drawn from the view the UI hands over. Each
// host's bars are drawn the way Tiny draws this machine's, from the levels,
// ticks and raised flags the host sent; nothing is recomputed here.
// ---------------------------------------------------------------------------
namespace {

const Gdiplus::Color kHostAmber(255, 255, 184, 72);
const Gdiplus::Color kHostRed(255, 255, 82, 92);
const Gdiplus::Color kHostInk(255, 237, 243, 251);
const Gdiplus::Color kHostQuiet(150, 205, 214, 226);
const Gdiplus::Color kHostWhiteHot(255, 245, 248, 252);

Gdiplus::Color WithAlpha(const Gdiplus::Color& color, const BYTE alpha) {
    return Gdiplus::Color(alpha, color.GetR(), color.GetG(), color.GetB());
}

Gdiplus::Color Lighter(const Gdiplus::Color& color) {
    return Gdiplus::Color(255, static_cast<BYTE>((color.GetR() + 255) / 2),
                          static_cast<BYTE>((color.GetG() + 255) / 2),
                          static_cast<BYTE>((color.GetB() + 255) / 2));
}

bool HostAnimations() {
    BOOL animations = FALSE;
    SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &animations, 0);
    return animations != FALSE;
}

// One bar as Tiny draws one: the faint track, the reading never below a
// sliver when there is one, the tick, raised by breathing its own accent.
void DrawHostBar(Gdiplus::Graphics& graphics, const Gdiplus::RectF& track,
                 const Gdiplus::Color& accent, const peer::RecordState* record, const bool present,
                 const bool dim, const bool animate, const std::uint64_t now_ms, const float s) {
    const bool raised = present && record != nullptr && record->raised;
    const BYTE pulse = compact::PulseAlpha(raised, animate, now_ms);
    Gdiplus::SolidBrush track_fill(
        WithAlpha(accent, raised ? static_cast<BYTE>(70 * pulse / 255) : 22));
    graphics.FillRectangle(&track_fill, track);
    if (raised) {
        Gdiplus::Pen outline(WithAlpha(accent, pulse), s);
        graphics.DrawRectangle(&outline, track);
    }
    if (!present || record == nullptr) return;
    if (record->level) {
        const float height = std::max(*record->level * track.Height, 1.5F * s);
        const Gdiplus::Color ink = record->alarm ? kHostWhiteHot : accent;
        Gdiplus::SolidBrush fill(WithAlpha(ink, dim ? 140 : 235));
        graphics.FillRectangle(&fill, track.X, track.GetBottom() - height, track.Width, height);
    }
    if (record->tick) {
        const float y = track.GetBottom() - *record->tick * track.Height;
        Gdiplus::Pen tick(Gdiplus::Color(150, 237, 243, 251), s);
        graphics.DrawLine(&tick, track.X, y, track.GetRight(), y);
    }
}

// A host's own area, framed by its protection or its loss.
void DrawHostFrame(Gdiplus::Graphics& graphics, const Gdiplus::RectF& area,
                   const osd_hosts::Host& host, const bool animate, const std::uint64_t now_ms,
                   const float s, const float radius_dip) {
    Gdiplus::GraphicsPath path;
    AddRoundedRectangle(path, area, radius_dip * s);
    const osd_hosts::Frame frame = osd_hosts::FrameFor(host);
    if (frame == osd_hosts::Frame::Amber || frame == osd_hosts::Frame::Red) {
        const Gdiplus::Color colour = frame == osd_hosts::Frame::Red ? kHostRed : kHostAmber;
        const BYTE pulse = compact::PulseAlpha(true, animate, now_ms);
        Gdiplus::SolidBrush fill(WithAlpha(colour, static_cast<BYTE>(pulse * 40 / 255)));
        graphics.FillPath(&fill, &path);
        Gdiplus::Pen pen(WithAlpha(colour, pulse), 1.25F * s);
        graphics.DrawPath(&pen, &path);
        return;
    }
    const bool offline = frame == osd_hosts::Frame::Offline;
    Gdiplus::SolidBrush fill(Gdiplus::Color(offline ? 5 : 12, 203, 215, 231));
    graphics.FillPath(&fill, &path);
    Gdiplus::Pen pen(Gdiplus::Color(offline ? 20 : 36, 203, 215, 231), s);
    graphics.DrawPath(&pen, &path);
}

// A host's bars for `metrics`, centred in `area`, with the records' initials
// under them when `letters` is given. A host that is not present has nothing
// to read: its tracks stay empty, never zero.
void DrawHostBars(Gdiplus::Graphics& graphics, const Gdiplus::RectF& area,
                  const osd_hosts::Host& host, const std::vector<compact::Metric>& metrics,
                  Gdiplus::Font* letters, const float max_width_dip, const float gap_dip,
                  const bool animate, const std::uint64_t now_ms, const float s) {
    const int n = static_cast<int>(metrics.size());
    if (n == 0) return;
    const float gap = gap_dip * s;
    const float row = letters != nullptr ? tiny::kLetterRowDip * s : 0.0F;
    const float width = std::min(
        max_width_dip * s, (area.Width - gap * static_cast<float>(n - 1)) / static_cast<float>(n));
    const float group = width * static_cast<float>(n) + gap * static_cast<float>(n - 1);
    const float left = area.X + (area.Width - group) / 2.0F;
    const bool present = host.Present();
    const bool dim = host.presence == peer::Presence::Dim;
    for (int i = 0; i < n; ++i) {
        const compact::Metric metric = metrics[static_cast<std::size_t>(i)];
        const peer::RecordState* record = osd_hosts::RecordOf(host, metric);
        const Gdiplus::RectF track{left + static_cast<float>(i) * (width + gap), area.Y, width,
                                   area.Height - row};
        const Gdiplus::Color accent = Accent(metric);
        DrawHostBar(graphics, track, accent, record, present, dim, animate, now_ms, s);
        if (letters != nullptr) {
            const bool raised = present && record != nullptr && record->raised;
            const wchar_t letter[2]{tiny::Letter(metric), L'\0'};
            DrawText(graphics, letter,
                     {track.X - 2.0F * s, track.GetBottom(), track.Width + 4.0F * s, row}, *letters,
                     raised ? WithAlpha(accent, 255)
                            : Gdiplus::Color(present ? 225 : 110, 214, 222, 234),
                     Gdiplus::StringAlignmentCenter);
        }
    }
}

// A host's state in words, where its bars are empty.
std::wstring HostStateText(const osd_hosts::Host& host) {
    switch (host.presence) {
        case peer::Presence::Lost:
            return localization::Format(L"失聯 {}", L"lost {}",
                                        peer::SilenceText(host.silent_s * 1'000));
        case peer::Presence::Offline:
            return std::wstring(localization::Select(L"離線", L"offline"));
        case peer::Presence::NotHeard:
            return std::wstring(localization::Select(L"尚未收到", L"not heard"));
        case peer::Presence::Online:
        case peer::Presence::Dim:
            break;
    }
    return {};
}

// Between the shared place geometry, in plain floats, and GDI+.
host_view::Box ToBox(const Gdiplus::RectF& rect) {
    return {rect.X, rect.Y, rect.Width, rect.Height};
}

Gdiplus::RectF ToRect(const host_view::Box& box) {
    return {box.x, box.y, box.width, box.height};
}

// The compact cell: the record's label like every other cell's, then one host
// as bars under its name, two side by side under their names, three or four
// in a 2 x 2 grid. Each host carries its own attention in its frame; the cell
// itself takes none, because a lit sand edge reads as the amber of a host on
// safe power.
void DrawHostsCell(Gdiplus::Graphics& graphics, const int opacity, const Gdiplus::RectF& cell,
                   const compact::Placement& placed, const osd_hosts::View& view,
                   Gdiplus::Font& small_font, Gdiplus::FontFamily& family, const bool animate,
                   const std::uint64_t now_ms, const float s) {
    const Gdiplus::Color accent = Accent(compact::Metric::Hosts);
    Gdiplus::GraphicsPath path;
    AddRoundedRectangle(path, cell, 3.0F * s);
    Gdiplus::SolidBrush background(WithAlpha(accent, compact::BackgroundAlpha(15, opacity)));
    Gdiplus::Pen border(WithAlpha(accent, 42), s);
    graphics.FillPath(&background, &path);
    graphics.DrawPath(&border, &path);
    const std::size_t shown = view.shown.size();
    // A host's name is not the record's: with one host the label still says
    // what the cell is, and the name goes with that host's bars.
    DrawText(graphics, CompactLabel(compact::Metric::Hosts),
             {cell.X + 4.0F * s, cell.Y + 1.0F * s, cell.Width - 8.0F * s, 14.0F * s}, small_font,
             accent, Gdiplus::StringAlignmentNear);
    if (view.paired > shown) {
        Gdiplus::Font note(&family, 7.5F * s, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
        DrawText(graphics, std::format(L"{}/{}", shown, view.paired),
                 {cell.X + 30.0F * s, cell.Y + 2.5F * s, cell.Width - 34.0F * s, 12.0F * s}, note,
                 WithAlpha(accent, 200), Gdiplus::StringAlignmentFar);
    }
    if (shown == 0) return;
    // The places the double-click reads too.
    const auto place = [&](const std::size_t i) {
        return ToRect(host_view::CellPlace(ToBox(cell), shown, i, s));
    };
    const auto metrics = osd_hosts::CellMetrics(placed);
    Gdiplus::Font letter_font(&family, tiny::kLetterEmDip * s, Gdiplus::FontStyleBold,
                              Gdiplus::UnitPixel);
    Gdiplus::Font name_font(&family, 6.5F * s, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
    if (shown == 1) {
        const osd_hosts::Host& host = view.shown[0];
        const Gdiplus::RectF content = place(0);
        DrawHostFrame(graphics, content, host, animate, now_ms, s, 2.0F);
        DrawText(graphics, host.name,
                 {content.X + 2.0F * s, content.Y, content.Width - 4.0F * s, 8.0F * s}, name_font,
                 host.Present() ? Gdiplus::Color(225, 214, 222, 234) : kHostQuiet,
                 Gdiplus::StringAlignmentCenter);
        DrawHostBars(graphics,
                     {content.X + 3.0F * s, content.Y + 8.5F * s, content.Width - 6.0F * s,
                      content.Height - 8.5F * s},
                     host, metrics, &letter_font, 11.0F, 3.0F, animate, now_ms, s);
        return;
    }
    if (shown == 2) {
        for (std::size_t i = 0; i < 2; ++i) {
            const osd_hosts::Host& host = view.shown[i];
            const Gdiplus::RectF column = place(i);
            DrawHostFrame(graphics, column, host, animate, now_ms, s, 2.0F);
            DrawText(graphics, host.name,
                     {column.X + 1.0F * s, column.Y, column.Width - 2.0F * s, 8.0F * s}, name_font,
                     host.Present() ? Gdiplus::Color(225, 214, 222, 234) : kHostQuiet,
                     Gdiplus::StringAlignmentCenter);
            DrawHostBars(graphics,
                         {column.X + 2.0F * s, column.Y + 8.5F * s, column.Width - 4.0F * s,
                          column.Height - 8.5F * s},
                         host, metrics, &letter_font, 6.0F, 1.5F, animate, now_ms, s);
        }
        return;
    }
    for (std::size_t i = 0; i < shown && i < 4; ++i) {
        const osd_hosts::Host& host = view.shown[i];
        const Gdiplus::RectF quarter = place(i);
        DrawHostFrame(graphics, quarter, host, animate, now_ms, s, 2.0F);
        DrawHostBars(graphics,
                     {quarter.X + 2.0F * s, quarter.Y + 2.0F * s, quarter.Width - 4.0F * s,
                      quarter.Height - 4.0F * s},
                     host, metrics, nullptr, 6.0F, 1.5F, animate, now_ms, s);
    }
}

// Tiny's ninth bar: four places, one per host, bottom to top in display
// order, so that fewer hosts stand on the baseline like every other bar
// rather than hang from the top. Alert or not, nothing more: an empty place
// draws nothing, an offline host its track, a present one a quiet fill, an
// alert the raised form. Its letter lights while any host is in alert.
void DrawHostsTinyBar(Gdiplus::Graphics& graphics, const Gdiplus::RectF& bar,
                      const osd_hosts::View& view, Gdiplus::Font& letter_font, const bool animate,
                      const std::uint64_t now_ms, const float s) {
    const Gdiplus::Color accent = Accent(compact::Metric::Hosts);
    const float gap = 1.5F * s;
    const float segment = (bar.Height - gap * 3.0F) / 4.0F;
    for (std::size_t i = 0; i < 4 && i < view.shown.size(); ++i) {
        const osd_hosts::Host& host = view.shown[i];
        const Gdiplus::RectF place{
            bar.X, bar.GetBottom() - segment - static_cast<float>(i) * (segment + gap), bar.Width,
            segment};
        Gdiplus::SolidBrush track(WithAlpha(accent, 26));
        graphics.FillRectangle(&track, place);
        if (!host.alert && !host.Present()) continue;
        const BYTE pulse = compact::PulseAlpha(host.alert, animate, now_ms);
        Gdiplus::SolidBrush fill(host.alert ? WithAlpha(Lighter(accent), pulse)
                                            : WithAlpha(accent, 120));
        graphics.FillRectangle(&fill, place);
        if (host.alert) {
            Gdiplus::Pen outline(WithAlpha(accent, pulse), s);
            graphics.DrawRectangle(&outline, place);
        }
    }
    const wchar_t letter[2]{tiny::Letter(compact::Metric::Hosts), L'\0'};
    DrawText(graphics, letter,
             {bar.X - 2.0F * s, bar.GetBottom(), bar.Width + 4.0F * s, tiny::kLetterRowDip * s},
             letter_font,
             view.AnyAlert() ? WithAlpha(accent, 255) : Gdiplus::Color(225, 214, 222, 234),
             Gdiplus::StringAlignmentCenter);
}

// One host's place: its frame, its name, its bars for `metrics` -- with their
// initials under them when `letters` is given -- and, over empty tracks, why
// it has nothing to read. The lane draws four across; a card one, two or four.
void DrawHostPanel(Gdiplus::Graphics& graphics, const Gdiplus::RectF& panel,
                   const osd_hosts::Host& host, const std::vector<compact::Metric>& metrics,
                   Gdiplus::Font& name_font, Gdiplus::Font& state_font, Gdiplus::Font* letters,
                   const bool animate, const std::uint64_t now_ms, const float s) {
    DrawHostFrame(graphics, panel, host, animate, now_ms, s, 3.0F);
    DrawText(graphics, host.name,
             {panel.X + 4.0F * s, panel.Y + 0.5F * s, panel.Width - 8.0F * s, 12.0F * s}, name_font,
             host.Present() ? kHostInk : kHostQuiet, Gdiplus::StringAlignmentNear);
    const Gdiplus::RectF bars{panel.X + 4.0F * s, panel.Y + 13.0F * s, panel.Width - 8.0F * s,
                              panel.Height - 14.0F * s};
    DrawHostBars(graphics, bars, host, metrics, letters, 9.0F, 2.0F, animate, now_ms, s);
    const std::wstring state = HostStateText(host);
    if (state.empty()) return;
    // Over the empty tracks, where a reading would have been.
    Gdiplus::StringFormat measure;
    measure.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
    Gdiplus::RectF measured;
    graphics.MeasureString(state.c_str(), -1, &state_font, Gdiplus::PointF(0.0F, 0.0F), &measure,
                           &measured);
    const float tracks = bars.Height - (letters != nullptr ? tiny::kLetterRowDip * s : 0.0F);
    const float plate_width = std::min(measured.Width + 8.0F * s, bars.Width);
    const Gdiplus::RectF plate{bars.X + (bars.Width - plate_width) / 2.0F,
                               bars.Y + (tracks - 12.0F * s) / 2.0F, plate_width, 12.0F * s};
    Gdiplus::SolidBrush plate_fill(Gdiplus::Color(200, 20, 26, 34));
    graphics.FillRectangle(&plate_fill, plate);
    DrawText(graphics, state, plate, state_font,
             host.presence == peer::Presence::Lost ? kHostRed : kHostQuiet,
             Gdiplus::StringAlignmentCenter);
}

// The expanded lane: the record's label in the label column, as every lane
// has, then four fixed places across the curves' span, each a host's name over
// all of its bars for the records the reader has on. A host with nothing to
// read says why over its empty tracks.
void DrawHostsLane(Gdiplus::Graphics& graphics, const int opacity, const Gdiplus::RectF& row,
                   const compact::Placement& placed, const osd_hosts::View& view,
                   Gdiplus::Font& label_font, Gdiplus::FontFamily& family,
                   const std::uint64_t now_ms, const float s) {
    const bool animate = HostAnimations();
    Gdiplus::SolidBrush background(
        Gdiplus::Color(compact::BackgroundAlpha(12, opacity), 255, 255, 255));
    graphics.FillRectangle(&background, row);
    // Same derived scale as DrawMetricLane, so the label and the places line
    // up with the lanes above.
    const float lane_scale = compact::LaneScale(row.Height);
    const auto label = compact::LaneLabelSpan(row.X, lane_scale);
    DrawText(graphics, CompactLabel(compact::Metric::Hosts),
             {label.x, row.Y, label.width, row.Height}, label_font, Accent(compact::Metric::Hosts),
             Gdiplus::StringAlignmentNear);
    if (view.shown.empty()) return;
    Gdiplus::Font name_font(&family, 9.0F * s, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
    Gdiplus::Font state_font(&family, 8.0F * s, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
    Gdiplus::Font letter_font(&family, tiny::kLetterEmDip * s, Gdiplus::FontStyleBold,
                              Gdiplus::UnitPixel);
    const auto metrics = osd_hosts::LaneMetrics(placed);
    for (std::size_t i = 0; i < 4 && i < view.shown.size(); ++i) {
        // The places the double-click reads too.
        const Gdiplus::RectF panel = ToRect(host_view::LanePlace(ToBox(row), i, s));
        DrawHostPanel(graphics, panel, view.shown[i], metrics, name_font, state_font, &letter_font,
                      animate, now_ms, s);
    }
}

// The Hosts card: the record's label, then the lane's places at the card's
// size -- one host alone, two side by side, three or four in a 2 x 2 grid,
// and four across when the card spans both columns, as on the lane. Each
// place carries all of its host's bars for the records the reader has on, with
// their initials where the place is tall enough for them.
void DrawHostsCard(Gdiplus::Graphics& graphics, const int opacity, const Gdiplus::RectF& card,
                   const bool wide,
                   const compact::Placement& placed, const osd_hosts::View& view,
                   Gdiplus::Font& label_font, Gdiplus::Font& note_font, Gdiplus::FontFamily& family,
                   const bool animate, const std::uint64_t now_ms, const float s) {
    const Gdiplus::Color accent = Accent(compact::Metric::Hosts);
    Gdiplus::GraphicsPath path;
    AddRoundedRectangle(path, card, 3.0F * s);
    Gdiplus::SolidBrush background(WithAlpha(accent, compact::BackgroundAlpha(15, opacity)));
    Gdiplus::Pen border(WithAlpha(accent, 42), s);
    graphics.FillPath(&background, &path);
    graphics.DrawPath(&border, &path);
    const Gdiplus::RectF label_row{card.X + 6.0F * s, card.Y + 2.0F * s, card.Width - 12.0F * s,
                                   18.0F * s};
    DrawText(graphics, CompactLabel(compact::Metric::Hosts), label_row, label_font, accent,
             Gdiplus::StringAlignmentNear);
    const std::size_t shown = std::min<std::size_t>(view.shown.size(), 4);
    if (view.paired > shown) {
        DrawText(graphics, std::format(L"{}/{}", shown, view.paired), label_row, note_font,
                 WithAlpha(accent, 230), Gdiplus::StringAlignmentFar);
    }
    if (shown == 0) return;
    Gdiplus::Font name_font(&family, 9.0F * s, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
    Gdiplus::Font state_font(&family, 8.0F * s, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
    Gdiplus::Font letter_font(&family, tiny::kLetterEmDip * s, Gdiplus::FontStyleBold,
                              Gdiplus::UnitPixel);
    const auto metrics = osd_hosts::LaneMetrics(placed);
    // The places the double-click reads too.
    const auto place = [&](const std::size_t i) {
        return ToRect(host_view::CardPlace(ToBox(card), wide, shown, i, s));
    };
    for (std::size_t i = 0; i < shown; ++i) {
        const Gdiplus::RectF panel = place(i);
        // Initials need their row under tracks still tall enough to read.
        const bool letters = panel.Height - 14.0F * s >= 24.0F * s;
        DrawHostPanel(graphics, panel, view.shown[i], metrics, name_font, state_font,
                      letters ? &letter_font : nullptr, animate, now_ms, s);
    }
}

}  // namespace

void OsdOverlay::FloatName(Gdiplus::Graphics& graphics, const topapp::Record record,
                           const Gdiplus::RectF& band, const float em_px,
                           const Gdiplus::Color& accent, const float scale,
                           const std::uint64_t now_ms, std::vector<AlertLabel>* deferred) const {
    const auto& shown = top_apps_[static_cast<std::size_t>(record)];
    if (!shown) return;
    AlertLabel label{band.X,         band.Y, band.Width,        band.Height,
                     em_px,          scale,  accent.GetValue(), shown->name,
                     shown->since_ms};
    if (deferred != nullptr) {
        deferred->push_back(std::move(label));
        return;
    }
    DrawAlertLabel(graphics, label.text, band, em_px, scale, label.argb,
                   now_ms > label.since_ms ? now_ms - label.since_ms : 0);
}

void OsdOverlay::DrawSurface(Gdiplus::Graphics& graphics, const Layout& layout,
                             const std::uint64_t now_ms, const HeaderMode header,
                             std::vector<AlertLabel>* deferred) const {
    const float s = layout.scale;
    // An app name over a curve: drawn here, or listed for the caller to draw
    // over pixels it keeps. Only the desktop window defers, and it scrolls;
    // whoever draws here is producing a still picture, which pages.
    const auto float_name = [&](const topapp::Record record, const Gdiplus::RectF& band,
                                const float em_px, const Gdiplus::Color accent) {
        FloatName(graphics, record, band, em_px, accent, s, now_ms, deferred);
    };
    const Gdiplus::RectF panel(0.0F, 0.0F,
                               static_cast<Gdiplus::REAL>(layout.width),
                               static_cast<Gdiplus::REAL>(layout.height));
    Gdiplus::GraphicsPath panel_path;
    AddRoundedRectangle(panel_path, panel, 7.0F * s);
    Gdiplus::LinearGradientBrush panel_brush(panel,
        Gdiplus::Color(compact::PanelAlpha(220, background_opacity_), 13, 28, 43),
        Gdiplus::Color(compact::PanelAlpha(200, background_opacity_), 8, 19, 31),
        Gdiplus::LinearGradientModeVertical);
    graphics.FillPath(&panel_brush, &panel_path);
    // Being moved: the outline lights up softly, so the window reads as lifted
    // and floating while it follows the pointer (owner, 2026-10-08). The
    // desktop window only; the game's copy is never being dragged.
    if (move_grab_ && header != HeaderMode::GameClock) {
        Gdiplus::RectF edge = panel;
        edge.Inflate(-1.0F * s, -1.0F * s);
        Gdiplus::GraphicsPath edge_path;
        AddRoundedRectangle(edge_path, edge, 6.0F * s);
        Gdiplus::Pen halo(Gdiplus::Color(70, 170, 220, 255), 2.5F * s);
        graphics.DrawPath(&halo, &edge_path);
        Gdiplus::Pen rim(Gdiplus::Color(170, 205, 235, 255), 1.0F * s);
        graphics.DrawPath(&rim, &edge_path);
    }

    Gdiplus::FontFamily family(L"Segoe UI");
    Gdiplus::Font title_font(&family, 10.0F * s, Gdiplus::FontStyleBold,
                             Gdiplus::UnitPixel);
    Gdiplus::Font status_font(&family, 9.5F * s, Gdiplus::FontStyleRegular,
                              Gdiplus::UnitPixel);
    Gdiplus::Font label_font(&family, 13.0F * s, Gdiplus::FontStyleBold,
                             Gdiplus::UnitPixel);
    Gdiplus::Font value_font(&family, 12.5F * s, Gdiplus::FontStyleBold,
                             Gdiplus::UnitPixel);
    // At one cell across the header is 84 dip and the two buttons take 50
    // of it. The label and the dot both sit under them at their usual
    // places, so the label goes and the dot moves to the left margin --
    // which is also what leaves 34 x 25 dip of grabbable drag strip.
    const int widest_columns =
        layout.columns < 0 ? -layout.columns : layout.columns;
    const bool show_title = !collapsed_ || compact::HeaderShowsTitle(widest_columns);
    if (show_title) {
        DrawText(graphics, L"GTG",
                 {10.0F * s, 2.0F * s, 30.0F * s, 22.0F * s}, title_font,
                 Gdiplus::Color(222, 237, 243, 251), Gdiplus::StringAlignmentNear);
    }
    static const std::deque<telemetry::Sample> empty;
    const auto& samples = history_ == nullptr ? empty : history_->Samples();
    // Read, not derived: UpdateFreshness evaluated it once for this tick.
    const telemetry::Freshness& freshness = freshness_;
    const bool stale = freshness.state == telemetry::FreshnessState::Delayed ||
                       freshness.state == telemetry::FreshnessState::Unavailable;
    std::wstring displayed_status = status_;
    Gdiplus::Color status_color = VisualColor(visual_);
    const bool protection_alert = visual_ == OsdVisual::Protected;
    if (protection_alert || visual_ == OsdVisual::Fault) {
        // An informational recovery banner must never cover a safety alert.
        if (visual_ == OsdVisual::Fault) {
            displayed_status = localization::Select(
                L"FAULT · 保護尚未確認", L"FAULT · Protection unverified");
        }
        if (stale || freshness.state == telemetry::FreshnessState::NoData) {
            displayed_status += localization::Select(L" · 資料過期", L" · stale");
        }
        status_color = protection_alert ? Gdiplus::Color(255, 255, 184, 72)
                                        : Gdiplus::Color(255, 255, 82, 92);
        Gdiplus::SolidBrush alert_accent(status_color);
        graphics.FillRectangle(&alert_accent, 2.0F * s, 5.0F * s, 3.0F * s, 15.0F * s);
    } else if (freshness.state == telemetry::FreshnessState::Delayed) {
        displayed_status = localization::Format(
            L"遙測延遲 · {:.1f} 秒", L"Telemetry delayed · {:.1f} s",
            static_cast<double>(freshness.age_ms) / 1'000.0);
        status_color = Gdiplus::Color(255, 255, 184, 72);
    } else if (freshness.state == telemetry::FreshnessState::Unavailable) {
        displayed_status = localization::Format(
            L"遙測無法使用 · {:.1f} 秒", L"Telemetry unavailable · {:.1f} s",
            static_cast<double>(freshness.age_ms) / 1'000.0);
        status_color = Gdiplus::Color(255, 255, 82, 92);
    } else if (freshness.state == telemetry::FreshnessState::Fresh &&
               now_ms < recovered_until_ms_) {
        displayed_status = localization::Select(
            L"遙測已恢復 · 圖表缺口已保留", L"Telemetry recovered · gap retained");
        status_color = Gdiplus::Color(255, 70, 210, 137);
    }
    // Without an NVIDIA GPU there is no GPU telemetry to miss: having none is
    // the expected state, not "No telemetry" in red, and the compact header
    // says what the expanded one does.
    const bool gpu_sourced = (unsourced_ & compact::kNvidiaRecords) == 0;
    const bool no_gpu_data =
        gpu_sourced && freshness.state == telemetry::FreshnessState::NoData;
    if (collapsed_) {
        const auto compact_status = compact::Resolve(visual_ == OsdVisual::Fault,
            protection_alert, freshness.state == telemetry::FreshnessState::Unavailable ||
                no_gpu_data,
            freshness.state == telemetry::FreshnessState::Delayed,
            visual_ == OsdVisual::Warning, visual_ == OsdVisual::Armed);
        switch (compact_status) {
        case compact::Status::Fault:
            displayed_status = localization::Select(L"FAULT · 保護未確認", L"FAULT · Unverified"); break;
        case compact::Status::Protected:
            displayed_status = localization::Select(L"ALERT · 安全功率", L"ALERT · Safe power"); break;
        case compact::Status::Unavailable:
            displayed_status = localization::Select(L"無遙測資料", L"No telemetry");
            status_color = Gdiplus::Color(255, 255, 82, 92); break;
        case compact::Status::Delayed:
            displayed_status = localization::Select(L"遙測延遲", L"Telemetry delayed"); break;
        case compact::Status::Warning:
            displayed_status = localization::Select(L"溫度警示", L"Temperature warning");
            status_color = VisualColor(OsdVisual::Warning); break;
        case compact::Status::Monitoring:
            displayed_status = localization::Select(L"監控中", L"Monitoring"); break;
        case compact::Status::Initializing:
            displayed_status = gpu_sourced
                ? localization::Select(L"初始化中", L"Initializing")
                : localization::Select(L"只監看", L"Monitoring only");
            break;
        }
        if ((protection_alert || visual_ == OsdVisual::Fault) && (stale || no_gpu_data)) {
            displayed_status += localization::Select(L" · 過期", L" · stale");
        }
    }
    BOOL animations = FALSE;
    if (collapsed_) SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &animations, 0);
    const bool attention = protection_alert || visual_ == OsdVisual::Fault ||
        visual_ == OsdVisual::Warning || stale || no_gpu_data;
    Gdiplus::SolidBrush dot(Gdiplus::Color(
        compact::PulseAlpha(collapsed_ && attention, animations != FALSE, now_ms),
        status_color.GetR(), status_color.GetG(), status_color.GetB()));
    const float dot_left = compact::StatusDotLeftDip(show_title) * s;
    graphics.FillEllipse(&dot, dot_left, 9.0F * s, 6.0F * s, 6.0F * s);
    float status_left = 58.0F * s;
    // The overlay's O. In the game's own copy
    // it is always yellow: that game has the overlay. On the desktop it says
    // what pressing it would do for the program in front -- indigo, attach;
    // yellow, live -- and flashes red when that program cannot take one.
    // Yellow is play time's, the only yellow on the dashboard.
    const bool in_game_copy = header == HeaderMode::GameClock;
    const bool o_spinning = !in_game_copy && overlay_mark_ == OverlayMark::Installing &&
                            busy_indicator_.Active() && active_action_ == CellAction::None;
    if ((in_game_copy || overlay_mark_ != OverlayMark::None) && !o_spinning) {
        const float mark_left = compact::OverlayMarkLeftDip(show_title) * s;
        const Gdiplus::RectF mark(mark_left, (12.0F - compact::kOverlayMarkHeightDip / 2.0F) * s,
                                  compact::kOverlayMarkWidthDip * s,
                                  compact::kOverlayMarkHeightDip * s);
        Gdiplus::Color mark_color(235, 40, 190, 222);  // indigo: attach
        if (in_game_copy || overlay_mark_ == OverlayMark::Live)
            mark_color = Gdiplus::Color(255, 255, 214, 64);
        if (!in_game_copy && now_ms < overlay_refusal_until_ms_)
            mark_color = Gdiplus::Color(255, 255, 82, 92);
        // A ring broken twice, point-symmetric: just right of twelve and
        // just left of six, each gap 30 degrees (GDI+ angles run clockwise
        // from three o'clock, so twelve is 270).
        const float stroke = 1.3F * s;
        Gdiplus::RectF ring = mark;
        ring.Inflate(-stroke / 2.0F, -stroke / 2.0F);
        Gdiplus::Pen ring_pen(mark_color, stroke);
        ring_pen.SetStartCap(Gdiplus::LineCapRound);
        ring_pen.SetEndCap(Gdiplus::LineCapRound);
        graphics.DrawArc(&ring_pen, ring, 305.0F, 150.0F);
        graphics.DrawArc(&ring_pen, ring, 125.0F, 150.0F);
        status_left = std::max(status_left, mark.GetRight() + 5.0F * s);
    }
    const bool show_clock = header != HeaderMode::Controls;
    // The clock takes the buttons' place: "23:59:59" at the title font, with
    // the same right margin the buttons leave.
    const float clock_width = 50.0F * s;
    const float header_buttons =
        show_clock ? clock_width
                   : static_cast<float>(compact::HeaderButtonWidth(layout.drag_height)) *
                         (ShowsLock() || ShowsDetailsButton() ? 2.0F : 1.0F);
    // Two cells across leaves 48 dip for the status, which fits only the
    // shortest Chinese string. Rather than truncate a warning into an
    // ellipsis, the header keeps the dot and drops the words: the colour
    // already says which state this is, and the detail lives in the main
    // window. Above two cells there is room for every string in either
    // language, so nothing changes there.
    const bool show_status_text =
        !collapsed_ || compact::HeaderShowsStatusText(widest_columns);
    if (show_status_text) {
        DrawText(graphics, displayed_status,
                 {status_left, 2.0F * s,
                  layout.width - header_buttons - status_left - 4.0F * s,
                  22.0F * s}, status_font,
                 status_color, Gdiplus::StringAlignmentNear);
    }
    // The hint line marks where the window can be grabbed, and under a
    // title it sits in the middle of the strip it describes. With no title
    // there is no middle to speak of: the line ended up under the status
    // dot, pointing at nothing in particular. The dot is already the only
    // thing in that corner, and the whole corner is draggable, so at one
    // cell across the line is simply not drawn.
    if (show_title) {
        Gdiplus::Pen handle(Gdiplus::Color(38, 203, 215, 231), 1.0F * s);
        graphics.DrawLine(&handle, layout.width / 2.0F - 10.0F * s, 23.0F * s,
                          layout.width / 2.0F + 10.0F * s, 23.0F * s);
    }
    // The buttons are square and narrower than the band is tall. At the
    // band's full 25 dip their 3-dip insets left a 6-dip gap that read as
    // two unrelated controls, and at one cell across the lock landed near
    // the middle of an 84-dip window. Nine tenths closes the gap, moves
    // both towards the corner they belong in, and widens the drag strip
    // from 34 to 40 dip in the process.
    const float button_w =
        static_cast<float>(compact::HeaderButtonWidth(layout.drag_height));
    // Everything inside a button is expressed against the band it used to
    // fill, so one factor rescales the whole glyph rather than a dozen
    // hand-adjusted offsets.
    const float bs = button_w / static_cast<float>(compact::kDragBandDip);
    const float button_y =
        (static_cast<float>(layout.drag_height) - button_w) / 2.0F;
    const float button_x = static_cast<float>(layout.width) - button_w;
    if (show_clock) {
        SYSTEMTIME local{};
        GetLocalTime(&local);
        const auto clock = compact::FormatWallClock(local.wHour, local.wMinute, local.wSecond);
        DrawText(graphics, clock.data(),
                 {static_cast<float>(layout.width) - clock_width - 4.0F * s, 2.0F * s,
                  clock_width, 22.0F * s},
                 title_font, Gdiplus::Color(222, 237, 243, 251), Gdiplus::StringAlignmentFar);
    }
    Gdiplus::SolidBrush button_fill(Gdiplus::Color(22, 203, 215, 231));
    // The chevron's plate sits 1.5 units left of centre in its square, so the
    // gap between the two plates equals the margin on the right: 4.5 units
    // each, where they were 6 and 3. That is the owner's redraw
    // (design/compact-ui-new-design-20261008.png, measured at 175 %: 6 and 7
    // px). Applied in both layouts so the chevron does not jump when the
    // dashboard folds; its hit square is unchanged.
    const float chevron_plate_x = button_x + 1.5F * bs;
    if (!show_clock) {
        graphics.FillRectangle(&button_fill, chevron_plate_x,
                               button_y + 3.0F * bs, 19.0F * bs, 19.0F * bs);
    }
    Gdiplus::Pen chevron(Gdiplus::Color(235, 224, 235, 248), 1.5F * bs);
    chevron.SetLineJoin(Gdiplus::LineJoinRound);
    // Every glyph is centred on its plate: 9.5 units in from the plate's
    // corner on both axes (a 19-unit plate). The chevron spans 9 units
    // across and 10.5..14.5 down. Glyphs used
    // to be nudged towards each other to narrow the gap between them; the
    // owner's 2026-10-08 redraw centres them instead, and off-centre is
    // what read as wrong (design/compact-ui-new-design-20261008.png).
    const float edge_y = button_y + (collapsed_ ? 10.5F : 14.5F) * bs;
    const float middle_y = button_y + (collapsed_ ? 14.5F : 10.5F) * bs;
    const Gdiplus::PointF arrow[]{
        {chevron_plate_x + 5.0F * bs, edge_y},
        {chevron_plate_x + 9.5F * bs, middle_y},
        {chevron_plate_x + 14.0F * bs, edge_y}};
    if (!show_clock) graphics.DrawLines(&chevron, arrow, 3);

    // The lock is offered only where arranging is possible: the compact
    // dashboard, and only in builds whose body receives pointer input.
    if (!show_clock && ShowsLock()) {
        const float lock_x = button_x - button_w;
        graphics.FillRectangle(&button_fill, lock_x + 3.0F * bs,
                               button_y + 3.0F * bs, 19.0F * bs, 19.0F * bs);
        // Locked is the resting state of an always-on-top window, so it
        // carries exactly the weight of the chevron beside it: the same
        // tint, the same pen, outline only. Unlocked is an alert -- amber
        // and filled. The two differ in weight and shape as well as
        // colour, so the state reads without relying on hue.
        //
        // The glyph is drawn a size smaller than its 19 dip button and
        // centred in it. A padlock is taller than a chevron at equal
        // width, so matching their widths would still leave the lock the
        // louder of the two; the extra padding is what evens them out.
        // The button itself, and the hit rectangle, are unchanged.
        const Gdiplus::Color lock_tint = compact_locked_
            ? Gdiplus::Color(235, 224, 235, 248)
            : Gdiplus::Color(235, 255, 184, 72);
        Gdiplus::Pen lock_pen(lock_tint, 1.4F * bs);
        lock_pen.SetLineJoin(Gdiplus::LineJoinRound);
        // Closed: the shackle sits on the body. Open: it shifts right. The
        // body is centred on the plate (7.75..17.25 across; the glyph runs
        // 6.75..18.5 down), and so is the closed shackle (9..16); the open
        // one keeps its offset, which is what says "open".
        const float body_top = button_y + 12.0F * bs;
        const float arc_x = lock_x + (compact_locked_ ? 9.0F : 10.75F) * bs;
        graphics.DrawArc(&lock_pen, arc_x, body_top - 5.25F * bs, 7.0F * bs,
                         7.0F * bs, 180.0F, 180.0F);
        const Gdiplus::RectF body(lock_x + 7.75F * bs, body_top,
                                  9.5F * bs, 6.5F * bs);
        if (compact_locked_) {
            graphics.DrawRectangle(&lock_pen, body);
        } else {
            Gdiplus::SolidBrush fill(lock_tint);
            graphics.FillRectangle(&fill, body);
        }
    }

    // Details' button, in the lock's square of the expanded header: a list,
    // three rows of a dot and a line, centred on the plate as the other
    // glyphs are. While Details is open the plate is lit, and the button
    // closes it.
    if (!show_clock && ShowsDetailsButton()) {
        const float list_x = button_x - button_w;
        Gdiplus::SolidBrush plate(details_record_ ? Gdiplus::Color(64, 203, 215, 231)
                                                  : Gdiplus::Color(22, 203, 215, 231));
        graphics.FillRectangle(&plate, list_x + 3.0F * bs, button_y + 3.0F * bs, 19.0F * bs,
                               19.0F * bs);
        const Gdiplus::Color ink(235, 224, 235, 248);
        Gdiplus::SolidBrush dot_ink(ink);
        Gdiplus::Pen line(ink, 1.4F * bs);
        line.SetStartCap(Gdiplus::LineCapRound);
        line.SetEndCap(Gdiplus::LineCapRound);
        // The plate runs 3..22 units on both axes; the glyph spans 7.35..17.65
        // across and 9..16 down, both centred on 12.5.
        for (int row = 0; row < 3; ++row) {
            const float y = button_y + (9.0F + 3.5F * static_cast<float>(row)) * bs;
            graphics.FillEllipse(&dot_ink, list_x + 7.35F * bs, y - 0.9F * bs, 1.8F * bs,
                                 1.8F * bs);
            graphics.DrawLine(&line, list_x + 11.0F * bs, y, list_x + 17.65F * bs, y);
        }
    }

    const telemetry::Sample* latest = history_ == nullptr ? nullptr : history_->Latest();
    const std::uint64_t end = freshness.latest_valid_ms.value_or(
        latest == nullptr ? now_ms : latest->monotonic_ms);
    const std::uint64_t start = end > kVisibleDurationMs ? end - kVisibleDurationMs : 0;
    // GPU readings from the newest GPU sample, CPU from its own newest one:
    // without an NVIDIA GPU there is no GPU sample, and CPU must still show.
    const std::optional<telemetry::Sample> reading =
        telemetry::PresentationReading(samples, freshness, now_ms);
    const telemetry::Sample* displayed_sample = reading ? &*reading : nullptr;
    const auto optional = [&](const MetricMember member) -> std::optional<double> {
        return displayed_sample == nullptr ? std::nullopt : displayed_sample->*member;
    };
    if (collapsed_ && tiny_) {
        DrawTinyCell(graphics, layout, now_ms, displayed_sample, stale, start, end);
    } else if (collapsed_) {
        // Same width/header/button coordinates as expanded mode; only the
        // chart body folds to one row. Never invent zero for missing data.
        Gdiplus::Font small_font(&family, 9.0F * s, Gdiplus::FontStyleRegular,
                                 Gdiplus::UnitPixel);
        // Geometry comes from the shared grid, the same one hit testing
        // uses. Render used to derive cell origins from its own copy of
        // these numbers, and two copies of one layout is exactly how the
        // expanded lanes drifted apart. A second pointer gesture would
        // have made any drift land on the wrong cell.
        const auto grid = compact::MakeCellGrid(layout.columns, layout.width, s);
        const float cell_width = grid.cell_width_dip * s;

        // A record describes itself, then one block draws every record the
        // same way. RAM and FPS are rows in that description rather than
        // special cases appended after it: they differ only in where their
        // value and their sparkline come from.
        enum class Spark { None, Telemetry, Memory, Fps, Network };
        // One format for every measurement below; MeasureString wraps by
        // default and a wrapped measurement is not the width that will be
        // drawn.
        Gdiplus::StringFormat measure_format;
        measure_format.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
        struct CellContent {
            std::wstring label;
            // Drawn after the label in a smaller face, when a record has a
            // unit that changes. Only network and FPS do: every other
            // record's unit is part of its value and never moves.
            //
            // The FPS record right-aligns this, so its resolution stacks
            // on the same edge as the backend below it: both boxes end at
            // x + cell_width - 4 by construction, with no shared constant
            // to keep in step. Network keeps it beside the label -- `MB/s`
            // is too short to survive being stranded at the far edge, and
            // a unit belongs to the word it qualifies.
            std::wstring unit;
            // Drawn on the value row, right of the value. The two small
            // slots carry the FPS record's backend and resolution, and
            // which goes where is not arbitrary: the label row has the
            // more room, because `FPS` is three characters while a value
            // like `120` plus its gap is wider. So the long string --
            // `3840x2160` -- takes the label row and the short one --
            // `D12` -- takes the value row. Put the other way round the
            // resolution had to shrink to about five point to fit.
            std::wstring footnote;
            // The resolution is the one small text that has to be read
            // rather than merely noticed, so it is drawn in a colour of
            // its own instead of the record's accent.
            bool unit_highlight{};
            std::wstring value;
            // When non-empty, `value` is drawn in these pieces instead of
            // as one run, so a piece can take a colour of its own. The
            // pieces must concatenate to `value`, which stays the
            // authority for fitting: the line then occupies the width it
            // was measured and sized for.
            std::vector<TextRun> value_runs;
            Gdiplus::Color accent{};
            MetricMember member{nullptr};
            double minimum_span{};
            bool unavailable{};
            bool attention{};   // the reading itself is the warning
            Spark spark{Spark::None};
            // Play time on the FPS record, in the sparkline's bottom-right
            // corner (play_clock.hpp, DrawPlayTime). Empty draws nothing.
            std::wstring corner;
        };
        const auto describe = [&](const compact::Metric metric) {
            CellContent c;
            c.label = CompactLabel(metric);
            c.accent = Accent(metric);
            c.unavailable = stale;
            c.spark = Spark::Telemetry;
            switch (metric) {
            case compact::Metric::Temperature:
                c.member = &telemetry::Sample::temperature_c;
                c.value = FormatMetric(optional(c.member), L" °C");
                c.minimum_span = 10.0;
                break;
            case compact::Metric::Power:
                c.member = &telemetry::Sample::power_w;
                c.value = FormatMetric(optional(c.member), L" W", 1);
                c.minimum_span = 100.0;
                break;
            case compact::Metric::Vram:
                c.member = &telemetry::Sample::vram_utilization_percent;
                c.value = FormatMetric(optional(c.member), L"%");
                c.minimum_span = 20.0;
                break;
            case compact::Metric::Gpu:
                c.member = &telemetry::Sample::gpu_utilization_percent;
                c.value = FormatMetric(optional(c.member), L"%");
                c.minimum_span = 20.0;
                break;
            case compact::Metric::Cpu:
                c.member = &telemetry::Sample::cpu_utilization_percent;
                c.value = FormatMetric(optional(c.member), L"%");
                c.minimum_span = 20.0;
                break;
            case compact::Metric::Ram: {
                // One coherent live reading, as in the expanded lane.
                const auto live = sysmem::Query();
                c.value = live.physical_percent
                    ? std::format(L"{:.0f}%", *live.physical_percent)
                    : L"-";
                c.unavailable = !live.physical_percent;
                c.attention = host_memory_low_ && live.physical_percent.has_value();
                c.spark = ram_history_ != nullptr ? Spark::Memory : Spark::None;
                break;
            }
            case compact::Metric::Network: {
                // Both directions in one unit, chosen from the peak over
                // the drawn window rather than the latest reading: the
                // instantaneous value crosses unit boundaries constantly,
                // and the label would flicker. The number and the curve
                // beneath it are then scaled by the same quantity.
                const auto* latest =
                    net_history_ == nullptr ? nullptr : net_history_->Latest();
                // The curve still scales to the window peak -- the
                // Spark::Network case below asks for it -- but the number
                // no longer depends on it at all.
                constexpr net::Unit unit = net::kDisplayUnit;
                c.unit = net::UnitSuffix(unit);
                const bool readable = latest != nullptr &&
                                      latest->received_bytes_per_second &&
                                      latest->sent_bytes_per_second;
                if (readable) {
                    const int rx = net::TenthsIn(
                        *latest->received_bytes_per_second, unit);
                    const int tx = net::TenthsIn(
                        *latest->sent_bytes_per_second, unit);
                    // Whole units, padded to two digits so the pair keeps
                    // its shape as the numbers change -- a cell whose text
                    // jumps between two and three characters twitches at
                    // the edge of vision, which is the opposite of what a
                    // glanceable readout is for. The separator is the one
                    // VRAM already uses.
                    // One decimal below a hundred, none above.
                    //
                    // The decimal is what makes a fixed megabyte scale
                    // usable at all: ordinary traffic is a fraction of one
                    // -- this machine idles between 0.1 and 0.5 -- and
                    // whole units would print `0 · 0` for all of it.
                    //
                    // Above a hundred it is the decimal that breaks the
                    // row instead. Measured: a saturated 10 GbE link reads
                    // `1192.1 · 1190.3` at 95.8 dip and would need 7.5 pt
                    // type to fit a 64 dip row, which is past legible.
                    // Without the decimals the same pair is 74.0 and fits
                    // at 10.5. Nobody needs to know whether 1192 MB/s was
                    // really 1192.1.
                    // The larger figure decides for both, so the pair
                    // keeps one shape. Formatting each for its own
                    // magnitude gives `297 · 31.5`, which reads as two
                    // unrelated measurements rather than one reading.
                    const bool coarse = rx >= 1000 || tx >= 1000;
                    const auto figure = [coarse](const int tenths) {
                        return coarse
                            ? std::format(L"{}", tenths / 10)
                            : std::format(L"{}.{}", tenths / 10, tenths % 10);
                    };
                    // Direction marks rather than a separator. The dot
                    // carried no information at all: nothing on screen
                    // said which figure was down and which was up, so the
                    // reader had to remember.
                    //
                    // Arrows rather than solid triangles. A filled
                    // triangle carries as much ink as a digit, so beside
                    // one it reads as a second glyph competing for
                    // attention instead of as a mark qualifying the
                    // number. An arrow is mostly stroke, so it sits back.
                    // They are drawn at full size for the same reason the
                    // triangles were reduced: the weight has to match the
                    // digits, and for these two shapes that means
                    // opposite adjustments.
                    //
                    // They take the record's accent, not a red/blue pair.
                    // Red already means something on this strip: the
                    // temperature record turns red when it is in trouble.
                    // A second, unrelated red -- for upload traffic, which
                    // is not a problem at all -- would make the colour
                    // mean two contradictory things in one glance.
                    const std::wstring down = figure(rx);
                    const std::wstring up = figure(tx);
                    //
                    // Suffixed rather than prefixed: the numbers are what
                    // the cell is read for, so they start at the left edge
                    // where the other seven records' numbers start, and
                    // the mark trails each one the way a unit does.
                    c.value = std::format(L"{}↓ {}↑", down, up);
                    c.value_runs = {
                        {down, kValuePrimary}, {L"\u2193 ", kNetworkMark},
                        {up, kValuePrimary}, {L"\u2191", kNetworkMark}};
                } else {
                    c.value = L"-";
                }
                c.unavailable = !readable;
                c.spark = net_history_ != nullptr ? Spark::Network : Spark::None;
                break;
            }
            case compact::Metric::Fps:
                c.value = fps_snapshot_.status == fps::Status::Ready
                    ? std::format(L"{:.0f}", fps_snapshot_.displayed_fps)
                    : L"-";
                // Beside the label, in the small face the NET cell already
                // uses for its unit: it is context for the number, not a
                // reading of its own, and it disappears with the number.
                c.unit = FpsResolutionText(fps_snapshot_);
                c.footnote = FpsBackendText(fps_snapshot_);
                c.unit_highlight = true;
                c.unavailable = fps_snapshot_.status != fps::Status::Ready;
                c.spark = fps_history_ != nullptr ? Spark::Fps : Spark::None;
                if (fps_history_ != nullptr)
                    c.corner = fps::FormatPlayTime(fps_history_->PlayTimeMs()).data();
                break;
            }
            return c;
        };

        const auto placed = CurrentPlacement();
        const bool host_animations = HostAnimations();
        for (int slot = 0; slot < placed.count; ++slot) {
            // Hosts draws its own content: hosts, not a reading.
            if (placed.cells[static_cast<std::size_t>(slot)] == compact::Metric::Hosts) {
                const auto origin = compact::CellOriginAt(grid, placed, slot);
                DrawHostsCell(graphics, background_opacity_,
                              {origin.x, origin.y, cell_width, compact::kCellHeightDip * s}, placed,
                              hosts_, small_font, family, host_animations, now_ms, s);
                continue;
            }
            const auto content =
                describe(placed.cells[static_cast<std::size_t>(slot)]);
            const auto origin = compact::CellOriginAt(grid, placed, slot);
            const float x = origin.x;
            const float y = origin.y;
            const Gdiplus::Color accent = content.accent;
            // Attention raises the cell's own accent rather than replacing
            // it. A record that changes colour under warning stops being
            // recognisable at a glance, which is the one thing the compact
            // dashboard exists to preserve; a brighter fill and a solid
            // border read as urgency while the record stays itself.
            const BYTE fill_alpha =
                compact::PlateAlpha(15, 46, content.attention, background_opacity_);
            const BYTE border_alpha = content.attention ? 190 : 42;
            Gdiplus::SolidBrush background(Gdiplus::Color(
                fill_alpha, accent.GetR(), accent.GetG(), accent.GetB()));
            Gdiplus::Pen border(Gdiplus::Color(
                border_alpha, accent.GetR(), accent.GetG(), accent.GetB()), s);
            Gdiplus::GraphicsPath path;
            AddRoundedRectangle(
                path, {x, y, cell_width, compact::kCellHeightDip * s}, 3.0F * s);
            graphics.FillPath(&background, &path);
            graphics.DrawPath(&border, &path);
            DrawText(graphics, content.label,
                {x + 4.0F * s, y + 1.0F * s, cell_width - 8.0F * s, 14.0F * s},
                small_font, accent, Gdiplus::StringAlignmentNear);
            if (!content.unit.empty()) {
                // A size below the label, so a record that has to show its
                // unit does not shout louder than the seven that do not.
                Gdiplus::RectF label_size;
                graphics.MeasureString(content.label.c_str(), -1, &small_font,
                                       Gdiplus::PointF(0.0F, 0.0F),
                                       &measure_format, &label_size);
                const float unit_room =
                    cell_width - 10.0F * s - label_size.Width;
                Gdiplus::Font unit_font(&family, 7.5F * s,
                                        Gdiplus::FontStyleRegular,
                                        Gdiplus::UnitPixel);
                // DrawText trims with an ellipsis, which for a resolution
                // would quietly produce a different number. Measure first
                // and say nothing rather than say something wrong; `MB/s`
                // has never come close to this and is unaffected.
                Gdiplus::RectF unit_measured;
                graphics.MeasureString(content.unit.c_str(), -1, &unit_font,
                                       Gdiplus::PointF(0.0F, 0.0F),
                                       &measure_format, &unit_measured);
                if (unit_measured.Width <= unit_room) {
                    DrawText(graphics, content.unit,
                        {x + 6.0F * s + label_size.Width, y + 2.5F * s,
                         unit_room, 12.0F * s},
                        unit_font,
                        content.unit_highlight
                            ? Gdiplus::Color(255, 198, 255, 110)
                            : Gdiplus::Color(190, accent.GetR(),
                                             accent.GetG(), accent.GetB()),
                        content.unit_highlight
                            ? Gdiplus::StringAlignmentFar
                            : Gdiplus::StringAlignmentNear);
                }
            }
            // The value steps down until it fits rather than being cut off
            // with an ellipsis. A truncated number is a different number,
            // and network throughput has no ceiling to design a width
            // against: measured, 999 · 999 fits at 12.5 and 1023 · 1023
            // needs 10.5.
            // The value is fitted against the WHOLE row. It does not give
            // ground to the footnote: the reading is what the record is
            // for, and the source annotation is a note about it. Measured
            // in a 72 dip cell, `120` at 12.5 and `3840x2160` at 7.5 come
            // to 66 dip against 64 available -- two dip short, which used
            // to cost the FPS number a whole size step. The footnote gives
            // up those two dip instead, below.
            const float value_row_width = cell_width - 8.0F * s;
            const float value_box = value_row_width;
            // Measured at the real font: `0.7 · 0.1` is 51.4 dip and
            // fits at full size, while both directions saturated on a
            // gigabit link -- `119.2 · 118.5` -- is 81.0 and needs 9.5.
            float value_size = 12.5F;
            Gdiplus::RectF value_measured;
            for (; value_size > 8.5F; value_size -= 1.0F) {
                Gdiplus::Font probe(&family, value_size * s,
                                    Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
                graphics.MeasureString(content.value.c_str(), -1, &probe,
                                       Gdiplus::PointF(0.0F, 0.0F),
                                       &measure_format, &value_measured);
                if (value_measured.Width <= value_box) break;
            }
            Gdiplus::Font fitted_value(&family, value_size * s,
                                       Gdiplus::FontStyleBold,
                                       Gdiplus::UnitPixel);
            const Gdiplus::Color value_color =
                content.unavailable ? Gdiplus::Color(180, 205, 214, 226)
                                    : Gdiplus::Color(255, 245, 248, 252);
            if (content.value_runs.empty()) {
                DrawText(graphics, content.value,
                    {x + 4.0F * s, y + 14.0F * s, value_box, 22.0F * s},
                    fitted_value, value_color, Gdiplus::StringAlignmentNear);
            } else {
                DrawRuns(graphics, content.value_runs,
                         {x + 4.0F * s, y + 14.0F * s, value_box, 22.0F * s},
                         fitted_value, Gdiplus::StringAlignmentNear);
            }
            // What the value did not use, rounded down by a small gap so
            // the two never touch. The footnote steps down until it fits
            // and is dropped entirely if it cannot -- an annotation that
            // has run out of room is worth less than a legible reading,
            // and a resolution with its digits cut off is a different
            // resolution.
            float footnote_size = 7.5F;
            bool footnote_fits = false;
            if (!content.footnote.empty()) {
                const float room =
                    value_row_width - value_measured.Width - 3.0F * s;
                Gdiplus::RectF footnote_measured;
                for (; footnote_size >= 5.5F; footnote_size -= 0.5F) {
                    Gdiplus::Font probe(&family, footnote_size * s,
                                        Gdiplus::FontStyleRegular,
                                        Gdiplus::UnitPixel);
                    graphics.MeasureString(content.footnote.c_str(), -1,
                                           &probe, Gdiplus::PointF(0.0F, 0.0F),
                                           &measure_format, &footnote_measured);
                    if (footnote_measured.Width <= room) {
                        footnote_fits = true;
                        break;
                    }
                }
            }
            if (footnote_fits) {
                Gdiplus::Font footnote_font(&family, footnote_size * s,
                                            Gdiplus::FontStyleRegular,
                                            Gdiplus::UnitPixel);
                // Right-aligned on the value row, nudged down towards the
                // value's baseline.
                //
                // The record's accent, because this slot now carries the
                // backend -- `D12` is context for the reading, not a
                // reading, and three letters stay legible quiet. The
                // resolution gets the loud colour, on the label row.
                DrawText(graphics, content.footnote,
                    {x + 4.0F * s, y + 16.0F * s, value_row_width, 20.0F * s},
                    footnote_font,
                    Gdiplus::Color(content.unavailable ? 120 : 225,
                                   accent.GetR(), accent.GetG(), accent.GetB()),
                    Gdiplus::StringAlignmentFar);
            }
            const Gdiplus::RectF spark_bounds{
                x + 5.0F * s, y + 37.0F * s, cell_width - 10.0F * s, 10.0F * s};
            switch (content.spark) {
            case Spark::None:
                break;
            case Spark::Telemetry:
                DrawCompactSparkline(graphics, samples, start, end,
                    content.member, spark_bounds,
                    Gdiplus::Color(content.unavailable ? 140 : 235,
                                   accent.GetR(), accent.GetG(), accent.GetB()),
                    content.minimum_span, s);
                break;
            case Spark::Memory:
                DrawMemorySparkline(graphics, ram_history_->Samples(),
                    start, end, spark_bounds,
                    Gdiplus::Color(235, kAccentRam.GetR(),
                                   kAccentRam.GetG(), kAccentRam.GetB()),
                    Gdiplus::Color(200, kAccentCommit.GetR(),
                                   kAccentCommit.GetG(), kAccentCommit.GetB()),
                    s);
                break;
            case Spark::Network:
                DrawNetworkSparkline(graphics, net_history_->Samples(),
                    start, end, spark_bounds,
                    net_history_->PeakWithin(start, end),
                    Gdiplus::Color(235, kAccentNetwork.GetR(),
                                   kAccentNetwork.GetG(), kAccentNetwork.GetB()),
                    Gdiplus::Color(200, kNetworkSent.GetR(),
                                   kNetworkSent.GetG(), kNetworkSent.GetB()),
                    s);
                break;
            case Spark::Fps:
                DrawFpsSparkline(graphics, fps_history_->Samples(),
                    start, end, spark_bounds,
                    Gdiplus::Color(235, kAccentFps.GetR(),
                                   kAccentFps.GetG(), kAccentFps.GetB()), s);
                break;
            }
            DrawPlayTime(graphics, content.corner, spark_bounds.GetRight(),
                         spark_bounds.GetBottom() + 1.0F * s, 8.0F * s, s);
            if (const auto record = AlertRecord(placed.cells[static_cast<std::size_t>(slot)])) {
                float_name(*record, spark_bounds, kAlertCellEmDip * s, accent);
            }
        }
    } else if (host_view_peer_ && header != HeaderMode::GameClock) {
        // Like Details, never in the game's copy.
        DrawHostView(graphics, layout);
    } else if (details_record_ && header != HeaderMode::GameClock) {
        // The game's copy cannot be clicked, so it never shows a table it
        // could not close: it keeps the lanes or cards.
        DrawDetails(graphics, layout, stale ? nullptr : displayed_sample);
    } else if (cards_) {
        DrawCards(graphics, layout, now_ms, displayed_sample, stale, start, end, deferred);
    } else {
    const std::wstring fps_value = fps_snapshot_.status == fps::Status::Ready
        ? std::format(L"{:.1f}", fps_snapshot_.displayed_fps) : L"-";
    const auto presentation_gaps = telemetry::FindPresentationGaps(samples, start, end);
    const std::optional<double> maximum_temperature =
        MaximumWithin(samples, start, end, &telemetry::Sample::temperature_c);
    const std::optional<double> maximum_vram_percent =
        MaximumWithin(samples, start, end, &telemetry::Sample::vram_utilization_percent);

    // Lanes follow the same arrangement as the compact cells. Each record
    // asks where it sits rather than being placed by the order of the
    // calls below, so the two views cannot drift apart.
    const auto expanded_placed = CurrentPlacement();
    // The lane count is the placement's, not a sum of the optional flags.
    // It was written out as `5 + ram + fps`, which is a third copy of the
    // rule about which records exist -- it did not know about the eighth,
    // so the window divided its height by seven, every lane came out too
    // tall and the last one fell past the bottom edge. The record was
    // drawn; it was simply drawn off the window.
    const int expanded_lanes = expanded_placed.count;
    const float row_height =
        ((static_cast<float>(layout.height) / s - 31.0F) /
             static_cast<float>(expanded_lanes) - 2.0F) * s;
    const float row_width = 376.0F * s;
    const float row_x = 6.0F * s;
    const float row_start = 31.0F * s;
    const auto lane_row = [&](const compact::Metric metric) {
        int slot = 0;
        for (int i = 0; i < expanded_placed.count; ++i) {
            if (expanded_placed.cells[static_cast<std::size_t>(i)] == metric) {
                slot = i;
                break;
            }
        }
        return Gdiplus::RectF{row_x,
            row_start + (row_height + 2.0F * s) * static_cast<float>(slot),
            row_width, row_height};
    };
    // lane_row answers slot 0 for a record that is not placed, so a lane is
    // drawn only for a placed record: without an NVIDIA GPU the GPU's records
    // are not placed, and their lanes would otherwise land on the first one.
    const auto lane_placed = [&](const compact::Metric metric) {
        for (int i = 0; i < expanded_placed.count; ++i) {
            if (expanded_placed.cells[static_cast<std::size_t>(i)] == metric) return true;
        }
        return false;
    };
    const std::optional<double> temperature = optional(&telemetry::Sample::temperature_c);
    const std::wstring temperature_maximum = maximum_temperature
        ? localization::Format(L"最高 {:.0f} °C", L"max {:.0f} °C",
                               *maximum_temperature) : L"";
    if (lane_placed(compact::Metric::Temperature)) {
        DrawMetricLane(graphics, background_opacity_, samples, start, end,
            lane_row(compact::Metric::Temperature),
            std::wstring(localization::Select(L"溫度", L"Temp")),
            FormatMetric(temperature, L" °C"),
            kAccentTemperature, compact::kTemperatureAxisBottomC, compact::kTemperatureAxisTopC,
            &telemetry::Sample::temperature_c, label_font, value_font,
            presentation_gaps, true,
            static_cast<double>(trigger_temperature_c_), temperature_maximum, stale);
    }

    const double power_maximum = compact::PowerAxisTop(maximum_power_w_, safe_power_w_);
    std::wstring power_value =
        FormatMetric(optional(&telemetry::Sample::power_w), L" W", 1);
    if (current_power_limit_w_) {
        power_value += std::format(L" ({:.0f} W)", *current_power_limit_w_);
    }
    if (lane_placed(compact::Metric::Power)) {
        DrawMetricLane(graphics, background_opacity_, samples, start, end,
            lane_row(compact::Metric::Power),
            std::wstring(localization::Select(L"功率", L"Power")),
            power_value,
            kAccentPower, 0.0, power_maximum,
            &telemetry::Sample::power_w, label_font, value_font,
            presentation_gaps, false,
            static_cast<double>(safe_power_w_), {}, stale);
    }
    const std::optional<double> vram_percent =
        optional(&telemetry::Sample::vram_utilization_percent);
    const std::optional<double> vram_used_gib =
        optional(&telemetry::Sample::vram_used_gib);
    std::wstring vram_value = L"—";
    if (vram_percent && vram_used_gib) {
        vram_value = std::format(L"{:.0f}% ({:.1f} GiB)", *vram_percent, *vram_used_gib);
    }
    const std::wstring vram_maximum = maximum_vram_percent
        ? localization::Format(L"最高 {:.0f}%", L"max {:.0f}%",
                               *maximum_vram_percent) : L"";
    if (lane_placed(compact::Metric::Vram)) {
        DrawMetricLane(graphics, background_opacity_, samples, start, end,
            lane_row(compact::Metric::Vram),
            L"VRAM %", vram_value,
            kAccentVram, 0.0, 100.0,
            &telemetry::Sample::vram_utilization_percent, label_font, value_font,
            presentation_gaps, false,
            std::nullopt, vram_maximum, stale);
    }
    if (lane_placed(compact::Metric::Gpu)) {
        DrawMetricLane(graphics, background_opacity_, samples, start, end,
            lane_row(compact::Metric::Gpu),
            L"GPU %", FormatMetric(optional(&telemetry::Sample::gpu_utilization_percent), L"%"),
            kAccentGpu, 0.0, 100.0,
            &telemetry::Sample::gpu_utilization_percent, label_font, value_font,
            presentation_gaps, false,
            std::nullopt, {}, stale);
    }
    DrawMetricLane(graphics, background_opacity_, samples, start, end,
        lane_row(compact::Metric::Cpu),
        L"CPU %", FormatMetric(optional(&telemetry::Sample::cpu_utilization_percent), L"%"),
        kAccentCpu, 0.0, 100.0,
        &telemetry::Sample::cpu_utilization_percent, label_font, value_font,
        presentation_gaps, false,
        std::nullopt, {}, stale);

    if (ram_enabled_) {
        const Gdiplus::RectF ram_row = lane_row(compact::Metric::Ram);
        const Gdiplus::Color ram_color(255, 255, 122, 196);
        const Gdiplus::Color commit_color(255, 228, 196, 76);
        // The readout is one coherent live reading; the history drives the
        // curve only. Mixing a stored percentage with a live capacity can
        // disagree, so both numbers come from the same query.
        const auto live = sysmem::Query();
        std::wstring ram_value = L"—";
        if (live.physical_percent && live.physical_used_gib) {
            ram_value = std::format(L"{:.0f}% ({:.1f} GiB)",
                                    *live.physical_percent,
                                    *live.physical_used_gib);
        }
        // Same derived scale as DrawMetricLane, not the raw DPI scale.
        const float ram_scale = compact::LaneScale(ram_row.Height);
        const auto ram_label = compact::LaneLabelSpan(ram_row.X, ram_scale);
        const auto ram_graph =
            compact::LaneGraphSpan(ram_row.X, ram_row.Width, ram_scale);
        Gdiplus::SolidBrush background(
            Gdiplus::Color(compact::BackgroundAlpha(12, background_opacity_), 255, 255, 255));
        graphics.FillRectangle(&background, ram_row);
        DrawText(graphics, L"RAM",
            {ram_label.x, ram_row.Y, ram_label.width, ram_row.Height},
            label_font, ram_color, Gdiplus::StringAlignmentNear);
        DrawText(graphics, ram_value,
            {ram_row.GetRight() - 140.0F * s, ram_row.Y,
             132.0F * s, 22.0F * ram_scale},
            value_font, Gdiplus::Color(255, 245, 248, 252),
            Gdiplus::StringAlignmentFar);
        if (ram_history_ != nullptr)
            DrawMemorySparkline(graphics, ram_history_->Samples(), start, end,
                {ram_graph.x, ram_row.Y + 23.0F * ram_scale,
                 ram_graph.width, ram_row.Height - 30.0F * ram_scale},
                Gdiplus::Color(235, ram_color.GetR(), ram_color.GetG(),
                               ram_color.GetB()),
                Gdiplus::Color(200, commit_color.GetR(), commit_color.GetG(),
                               commit_color.GetB()),
                ram_scale);
    }
    if (net_enabled_) {
        const Gdiplus::RectF net_row = lane_row(compact::Metric::Network);
        const float net_scale = compact::LaneScale(net_row.Height);
        const auto net_label = compact::LaneLabelSpan(net_row.X, net_scale);
        const auto net_graph =
            compact::LaneGraphSpan(net_row.X, net_row.Width, net_scale);
        Gdiplus::SolidBrush background(
            Gdiplus::Color(compact::BackgroundAlpha(12, background_opacity_), 255, 255, 255));
        graphics.FillRectangle(&background, net_row);
        const double peak =
            net_history_ == nullptr ? 0.0 : net_history_->PeakWithin(start, end);
        // The same fixed unit as the cell: one number must mean one thing
        // in both views, or switching between them reads as a jump.
        constexpr net::Unit unit = net::kDisplayUnit;
        DrawText(graphics,
            std::wstring(localization::Select(L"網路", L"NET")),
            {net_label.x, net_row.Y, net_label.width, net_row.Height},
            label_font, kAccentNetwork, Gdiplus::StringAlignmentNear);
        const auto* net_latest =
            net_history_ == nullptr ? nullptr : net_history_->Latest();
        const bool readable = net_latest != nullptr &&
                              net_latest->received_bytes_per_second &&
                              net_latest->sent_bytes_per_second;
        const int rx = readable
            ? net::TenthsIn(*net_latest->received_bytes_per_second, unit) : 0;
        const int tx = readable
            ? net::TenthsIn(*net_latest->sent_bytes_per_second, unit) : 0;
        // The unit rides with the value here, not on the label: every
        // other lane reads `52 °C`, `110.0 W`, `32% (30.6 GiB)`, and the
        // lane has the width for it. The compact cell puts it on the
        // label only because 64 dip has no room for both.
        //
        // The direction marks are the compact cell's, in the same colour
        // and on the same side of their figure. One number has to mean
        // one thing in both views, and so does one mark: a reader who
        // learns the cell must not have to learn the lane again.
        const Gdiplus::RectF net_value_box{
            net_row.GetRight() - 140.0F * s, net_row.Y,
            132.0F * s, 22.0F * net_scale};
        if (readable) {
            DrawRuns(graphics,
                {{std::format(L"{}.{}", rx / 10, rx % 10), kValuePrimary},
                 {L"↓ ", kNetworkMark},
                 {std::format(L"{}.{}", tx / 10, tx % 10), kValuePrimary},
                 {L"↑ ", kNetworkMark},
                 {std::wstring(net::UnitSuffix(unit)), kValuePrimary}},
                net_value_box, value_font, Gdiplus::StringAlignmentFar);
        } else {
            DrawText(graphics, std::wstring(L"-"), net_value_box,
                     value_font, kValuePrimary,
                     Gdiplus::StringAlignmentFar);
        }
        if (net_history_ != nullptr)
            DrawNetworkSparkline(graphics, net_history_->Samples(), start, end,
                {net_graph.x, net_row.Y + 23.0F * net_scale,
                 net_graph.width, net_row.Height - 30.0F * net_scale},
                peak,
                Gdiplus::Color(235, kAccentNetwork.GetR(),
                               kAccentNetwork.GetG(), kAccentNetwork.GetB()),
                Gdiplus::Color(215, kNetworkSent.GetR(), kNetworkSent.GetG(),
                               kNetworkSent.GetB()),
                net_scale);
    }
    if (fps_enabled_) {
        const Gdiplus::RectF fps_row = lane_row(compact::Metric::Fps);
        // Same derived scale as DrawMetricLane, not the raw DPI scale.
        const float fps_scale = compact::LaneScale(fps_row.Height);
        const auto fps_label = compact::LaneLabelSpan(fps_row.X, fps_scale);
        const auto fps_graph =
            compact::LaneGraphSpan(fps_row.X, fps_row.Width, fps_scale);
        Gdiplus::SolidBrush background(
            Gdiplus::Color(compact::BackgroundAlpha(12, background_opacity_), 255, 255, 255));
        graphics.FillRectangle(&background, fps_row);
        DrawText(graphics, L"FPS",
            {fps_label.x, fps_row.Y, fps_label.width, fps_row.Height},
            label_font, kAccentFps,
            Gdiplus::StringAlignmentNear);
        // The frame source, where the other lanes put their "max" note.
        const std::wstring fps_source = FpsSource(fps_snapshot_);
        float fps_annotation_width = 0.0F;
        if (!fps_source.empty()) {
            Gdiplus::StringFormat measure;
            measure.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
            Gdiplus::RectF measured;
            graphics.MeasureString(fps_source.c_str(), -1, &label_font,
                                   Gdiplus::PointF(0.0F, 0.0F), &measure,
                                   &measured);
            fps_annotation_width = measured.Width;
            DrawText(graphics, fps_source,
                {fps_graph.x, fps_row.Y, fps_row.Width - 240.0F * fps_scale,
                 22.0F * fps_scale},
                label_font,
                Gdiplus::Color(230, kAccentFps.GetR(), kAccentFps.GetG(),
                               kAccentFps.GetB()),
                Gdiplus::StringAlignmentNear);
        }
        // The same measured span the other lanes use, rather than the
        // constant that cut "349.5 W (350 W)" before it was fixed there.
        const auto fps_value_span = compact::LaneValueSpan(
            fps_row.X, fps_row.Width, fps_annotation_width, fps_scale);
        DrawText(graphics, fps_value,
            {fps_value_span.x, fps_row.Y, fps_value_span.width,
             22.0F * fps_scale},
            value_font, Gdiplus::Color(255, 245, 248, 252),
            Gdiplus::StringAlignmentFar);
        if (fps_history_ != nullptr) {
            const Gdiplus::RectF fps_curve{fps_graph.x, fps_row.Y + 23.0F * fps_scale,
                                           fps_graph.width, fps_row.Height - 30.0F * fps_scale};
            DrawFpsSparkline(graphics, fps_history_->Samples(), start, end,
                fps_curve, Gdiplus::Color(235, 92, 220, 215), fps_scale);
            // In the curve's bottom-right corner, as on the compact cell.
            // The corner is lane geometry, but the face and its plate are
            // text and take the DPI scale like every other face in the lane.
            // LaneScale is a vertical ratio that shrinks as records are
            // added: at eight records it is 0.75, which drew this half a size
            // above the compact cell's 8 dip as about 6.3 -- smaller than the
            // cell it is meant to outsize.
            DrawPlayTime(graphics, fps::FormatPlayTime(fps_history_->PlayTimeMs()).data(),
                         fps_curve.GetRight(), fps_curve.GetBottom(), 8.5F * s, s);
        }
    }

    if (hosts_enabled_) {
        DrawHostsLane(graphics, background_opacity_, lane_row(compact::Metric::Hosts),
                      expanded_placed, hosts_,
                      label_font, family, now_ms, s);
    }

    // Last, so a name floats above everything in its lane. The curve
    // rectangle is the one DrawMetricLane plots in; the face is from the DPI
    // scale, never from LaneScale, for the reason given at the play time.
    for (const compact::Metric metric : {compact::Metric::Vram, compact::Metric::Gpu,
                                         compact::Metric::Cpu, compact::Metric::Ram}) {
        if (!lane_placed(metric)) continue;
        const Gdiplus::RectF row = lane_row(metric);
        const float lane_scale = compact::LaneScale(row.Height);
        const auto graph = compact::LaneGraphSpan(row.X, row.Width, lane_scale);
        const float curve_top = row.Y + 23.0F * lane_scale;
        const float curve_height = row.Height - 30.0F * lane_scale;
        const float band_height = std::min(kAlertLaneBandDip * s, curve_height);
        const Gdiplus::RectF band{graph.x, curve_top + (curve_height - band_height) / 2.0F,
                                  graph.width, band_height};
        float_name(*AlertRecord(metric), band,
                   std::min(kAlertLaneEmDip * s, band_height - 2.0F * s), Accent(metric));
    }
    }
    if (collapsed_) DrawFoldControl(graphics, layout, header);
}

// The expanded view as cards: every placed record in the reader's order, as a
// large compact cell -- the same accent fill and border, raised the same way --
// carrying everything its lane carries: the whole reading (the power limit,
// VRAM's and RAM's sizes, network's unit), the window's maximum where the lane
// shows one, the frame source, and the lane's own curve with its thresholds
// and gaps. A number on a card is the number on the lane; nothing here is
// measured or formatted a second way (owner, 2026-11-02: cards must not show
// less than the lanes).
void OsdOverlay::DrawCards(Gdiplus::Graphics& graphics, const Layout& layout,
                           const std::uint64_t now_ms, const telemetry::Sample* reading,
                           const bool stale, const std::uint64_t start, const std::uint64_t end,
                           std::vector<AlertLabel>* deferred) const {
    const float s = layout.scale;
    static const std::deque<telemetry::Sample> empty;
    const auto& samples = history_ == nullptr ? empty : history_->Samples();
    const auto optional = [&](const MetricMember member) -> std::optional<double> {
        return reading == nullptr ? std::nullopt : reading->*member;
    };
    const auto gaps = telemetry::FindPresentationGaps(samples, start, end);
    Gdiplus::FontFamily family(L"Segoe UI");
    Gdiplus::Font label_font(&family, 13.0F * s, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
    Gdiplus::Font note_font(&family, 9.5F * s, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
    Gdiplus::StringFormat measure;
    measure.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
    const auto width_of = [&](const std::wstring& text, Gdiplus::Font& font) {
        if (text.empty()) return 0.0F;
        Gdiplus::RectF measured;
        graphics.MeasureString(text.c_str(), -1, &font, Gdiplus::PointF(0.0F, 0.0F), &measure,
                               &measured);
        return measured.Width;
    };

    const float width_dip = static_cast<float>(layout.width) / s;
    const float height_dip = static_cast<float>(layout.height) / s;
    const auto placed = CurrentPlacement();
    const bool animate = HostAnimations();
    for (int slot = 0; slot < placed.count; ++slot) {
        const compact::Metric metric = placed.cells[static_cast<std::size_t>(slot)];
        const compact::CardBox box = compact::CardAt(slot, placed.count, width_dip, height_dip);
        const Gdiplus::RectF card{box.x * s, box.y * s, box.width * s, box.height * s};
        if (metric == compact::Metric::Hosts) {
            DrawHostsCard(graphics, background_opacity_, card, box.width > width_dip / 2.0F,
                          placed, hosts_, label_font,
                          note_font, family, animate, now_ms, s);
            continue;
        }

        // What the lane says, record by record.
        const Gdiplus::Color accent = Accent(metric);
        std::wstring value = L"—";
        std::vector<TextRun> runs;
        std::wstring note;
        bool unavailable = stale;
        bool attention = false;
        switch (metric) {
            case compact::Metric::Temperature: {
                value = FormatMetric(optional(&telemetry::Sample::temperature_c), L" °C");
                const auto maximum =
                    MaximumWithin(samples, start, end, &telemetry::Sample::temperature_c);
                if (maximum)
                    note = localization::Format(L"最高 {:.0f} °C", L"max {:.0f} °C", *maximum);
                break;
            }
            case compact::Metric::Power:
                value = FormatMetric(optional(&telemetry::Sample::power_w), L" W", 1);
                if (current_power_limit_w_)
                    value += std::format(L" ({:.0f} W)", *current_power_limit_w_);
                break;
            case compact::Metric::Vram: {
                const auto percent = optional(&telemetry::Sample::vram_utilization_percent);
                const auto used = optional(&telemetry::Sample::vram_used_gib);
                if (percent && used) value = std::format(L"{:.0f}% ({:.1f} GiB)", *percent, *used);
                const auto maximum = MaximumWithin(samples, start, end,
                                                   &telemetry::Sample::vram_utilization_percent);
                if (maximum) note = localization::Format(L"最高 {:.0f}%", L"max {:.0f}%", *maximum);
                break;
            }
            case compact::Metric::Gpu:
                value = FormatMetric(optional(&telemetry::Sample::gpu_utilization_percent), L"%");
                break;
            case compact::Metric::Cpu:
                value = FormatMetric(optional(&telemetry::Sample::cpu_utilization_percent), L"%");
                break;
            case compact::Metric::Ram: {
                // One coherent live reading, as the lane and the cell take it.
                const auto live = sysmem::Query();
                if (live.physical_percent && live.physical_used_gib) {
                    value = std::format(L"{:.0f}% ({:.1f} GiB)", *live.physical_percent,
                                        *live.physical_used_gib);
                }
                unavailable = !live.physical_percent;
                attention = host_memory_low_ && live.physical_percent.has_value();
                break;
            }
            case compact::Metric::Network: {
                constexpr net::Unit unit = net::kDisplayUnit;
                const auto* latest = net_history_ == nullptr ? nullptr : net_history_->Latest();
                const bool readable = latest != nullptr && latest->received_bytes_per_second &&
                                      latest->sent_bytes_per_second;
                unavailable = !readable;
                if (readable) {
                    const int rx = net::TenthsIn(*latest->received_bytes_per_second, unit);
                    const int tx = net::TenthsIn(*latest->sent_bytes_per_second, unit);
                    runs = {{std::format(L"{}.{}", rx / 10, rx % 10), kValuePrimary},
                            {L"↓ ", kNetworkMark},
                            {std::format(L"{}.{}", tx / 10, tx % 10), kValuePrimary},
                            {L"↑ ", kNetworkMark},
                            {std::wstring(net::UnitSuffix(unit)), kValuePrimary}};
                    value.clear();
                    for (const auto& run : runs)
                        value += run.text;
                } else {
                    value = L"-";
                }
                break;
            }
            case compact::Metric::Fps:
                unavailable = fps_snapshot_.status != fps::Status::Ready;
                value = unavailable ? L"-" : std::format(L"{:.1f}", fps_snapshot_.displayed_fps);
                note = FpsSource(fps_snapshot_);
                break;
            case compact::Metric::Hosts:
                break;
        }

        // The frame, as a compact cell's.
        Gdiplus::GraphicsPath path;
        AddRoundedRectangle(path, card, 3.0F * s);
        Gdiplus::SolidBrush background(
            WithAlpha(accent, compact::PlateAlpha(15, 46, attention, background_opacity_)));
        Gdiplus::Pen border(WithAlpha(accent, attention ? 190 : 42), s);
        graphics.FillPath(&background, &path);
        graphics.DrawPath(&border, &path);

        // The label, and on its row the note, right-aligned in what the label
        // leaves. A note that cannot fit steps down and is dropped before it
        // is cut: a maximum with its digits gone is a different maximum.
        const Gdiplus::RectF label_row{card.X + 6.0F * s, card.Y + 2.0F * s, card.Width - 12.0F * s,
                                       18.0F * s};
        const std::wstring label = CompactLabel(metric);
        DrawText(graphics, label, label_row, label_font, accent, Gdiplus::StringAlignmentNear);
        if (!note.empty()) {
            const float room = label_row.Width - width_of(label, label_font) - 8.0F * s;
            for (float size = 9.5F; size >= 7.5F; size -= 0.5F) {
                Gdiplus::Font face(&family, size * s, Gdiplus::FontStyleRegular,
                                   Gdiplus::UnitPixel);
                if (width_of(note, face) > room) continue;
                DrawText(graphics, note, label_row, face, WithAlpha(accent, 230),
                         Gdiplus::StringAlignmentFar);
                break;
            }
        }

        // The reading, stepped down until it fits rather than cut.
        const Gdiplus::RectF value_row{card.X + 6.0F * s, card.Y + 20.0F * s,
                                       card.Width - 12.0F * s, 22.0F * s};
        float value_size = 15.0F;
        for (; value_size > 9.0F; value_size -= 0.5F) {
            Gdiplus::Font probe(&family, value_size * s, Gdiplus::FontStyleBold,
                                Gdiplus::UnitPixel);
            if (width_of(value, probe) <= value_row.Width) break;
        }
        Gdiplus::Font value_font(&family, value_size * s, Gdiplus::FontStyleBold,
                                 Gdiplus::UnitPixel);
        if (runs.empty()) {
            DrawText(graphics, value, value_row, value_font,
                     unavailable ? Gdiplus::Color(190, 205, 214, 226) : kValuePrimary,
                     Gdiplus::StringAlignmentNear);
        } else {
            DrawRuns(graphics, runs, value_row, value_font, Gdiplus::StringAlignmentNear);
        }

        // The lane's curve, in what is left. A card too short for one keeps
        // its label and its reading.
        const Gdiplus::RectF curve{card.X + 6.0F * s, card.Y + 44.0F * s, card.Width - 12.0F * s,
                                   card.Height - 48.0F * s};
        if (curve.Height < 10.0F * s) continue;
        switch (metric) {
            case compact::Metric::Temperature:
                DrawMetricCurve(graphics, samples, start, end, curve, accent,
                                compact::kTemperatureAxisBottomC, compact::kTemperatureAxisTopC,
                                &telemetry::Sample::temperature_c, gaps, true,
                                static_cast<double>(trigger_temperature_c_), s);
                break;
            case compact::Metric::Power:
                DrawMetricCurve(graphics, samples, start, end, curve, accent, 0.0,
                                compact::PowerAxisTop(maximum_power_w_, safe_power_w_),
                                &telemetry::Sample::power_w, gaps, false,
                                static_cast<double>(safe_power_w_), s);
                break;
            case compact::Metric::Vram:
                DrawMetricCurve(graphics, samples, start, end, curve, accent, 0.0, 100.0,
                                &telemetry::Sample::vram_utilization_percent, gaps, false,
                                std::nullopt, s);
                break;
            case compact::Metric::Gpu:
                DrawMetricCurve(graphics, samples, start, end, curve, accent, 0.0, 100.0,
                                &telemetry::Sample::gpu_utilization_percent, gaps, false,
                                std::nullopt, s);
                break;
            case compact::Metric::Cpu:
                DrawMetricCurve(graphics, samples, start, end, curve, accent, 0.0, 100.0,
                                &telemetry::Sample::cpu_utilization_percent, gaps, false,
                                std::nullopt, s);
                break;
            case compact::Metric::Ram:
                if (ram_history_ != nullptr) {
                    DrawMemorySparkline(graphics, ram_history_->Samples(), start, end, curve,
                                        WithAlpha(kAccentRam, 235), WithAlpha(kAccentCommit, 200),
                                        s);
                }
                break;
            case compact::Metric::Network:
                if (net_history_ != nullptr) {
                    DrawNetworkSparkline(graphics, net_history_->Samples(), start, end, curve,
                                         net_history_->PeakWithin(start, end),
                                         WithAlpha(kAccentNetwork, 235),
                                         WithAlpha(kNetworkSent, 215), s);
                }
                break;
            case compact::Metric::Fps:
                if (fps_history_ != nullptr) {
                    DrawFpsSparkline(graphics, fps_history_->Samples(), start, end, curve,
                                     WithAlpha(kAccentFps, 235), s);
                    DrawPlayTime(graphics, fps::FormatPlayTime(fps_history_->PlayTimeMs()).data(),
                                 curve.GetRight(), curve.GetBottom(), 8.5F * s, s);
                }
                break;
            case compact::Metric::Hosts:
                break;
        }
        // Last, so a name floats over its curve, centred in it as on a lane.
        if (const auto record = AlertRecord(metric)) {
            const float band_height = std::min(kAlertLaneBandDip * s, curve.Height);
            const Gdiplus::RectF band{curve.X, curve.Y + (curve.Height - band_height) / 2.0F,
                                      curve.Width, band_height};
            FloatName(graphics, *record, band,
                      std::min(kAlertLaneEmDip * s, band_height - 2.0F * s), accent, s, now_ms,
                      deferred);
        }
    }
}

// Tiny's cell: one bar per placed record, in the reader's order, each with its
// initial under it, and no values.
namespace {

// The column's name in Details' title and headings.
std::wstring DetailsLabel(const topapp::Column column) {
    switch (column) {
        case topapp::Column::Gpu:
            return L"GPU";
        case topapp::Column::Vram:
            return L"VRAM";
        case topapp::Column::Cpu:
            return L"CPU";
        case topapp::Column::Ram:
            return L"RAM";
        case topapp::Column::Network:
            return L"NET";
    }
    return {};
}

// A heading also carries the unit where the cells cannot: NET's figures are
// bare MB/s, the one unit the network is shown in.
std::wstring DetailsHeading(const topapp::Column column) {
    return column == topapp::Column::Network ? L"NET MB/s" : DetailsLabel(column);
}

// The App heading says what the column shows; clicking it switches.
std::wstring_view NameHeading(const details::NameView view) {
    switch (view) {
        case details::NameView::Location:
            return localization::Select(L"位置", L"Location");
        case details::NameView::Pid:
            return L"PID";
        case details::NameView::Name:
            break;
    }
    return localization::Select(L"應用程式", L"App");
}

// The word on a column's action.
std::wstring_view DetailsActionLabel(const details::Action action, const bool armed) {
    // Armed, End and Force ask the one question a second press answers.
    if (armed && details::Ends(action)) return localization::Select(L"確定？", L"Sure?");
    switch (action) {
        case details::Action::Reclaim:
            return localization::Select(L"回收", L"Reclaim");
        case details::Action::Latency:
            return localization::Select(L"測延遲", L"Latency");
        case details::Action::End:
            return localization::Select(L"結束", L"End");
        case details::Action::Force:
            return localization::Select(L"強制", L"Force");
        case details::Action::None:
            break;
    }
    return {};
}

// The back control at the title's start: the header buttons' plate with a
// chevron.
void DrawDetailsBack(Gdiplus::Graphics& graphics, const Gdiplus::RectF& box, const float s) {
    Gdiplus::GraphicsPath plate;
    AddRoundedRectangle(plate, box, 3.0F * s);
    Gdiplus::SolidBrush fill(Gdiplus::Color(30, 203, 215, 231));
    graphics.FillPath(&fill, &plate);
    Gdiplus::Pen pen(Gdiplus::Color(235, 224, 235, 248), 1.5F * s);
    pen.SetStartCap(Gdiplus::LineCapRound);
    pen.SetEndCap(Gdiplus::LineCapRound);
    pen.SetLineJoin(Gdiplus::LineJoinRound);
    const float cx = box.X + box.Width / 2.0F;
    const float cy = box.Y + box.Height / 2.0F;
    const float arm = 4.0F * s;
    const Gdiplus::PointF chevron[]{
        {cx + arm / 2.0F, cy - arm}, {cx - arm / 2.0F, cy}, {cx + arm / 2.0F, cy + arm}};
    graphics.DrawLines(&pen, chevron, 3);
}

// The action at the title's end: a word on a plate outlined in the column's
// accent, so it reads as something the column does rather than a way out.
// Ending a process is outlined in red instead, and an armed control is filled
// with it.
void DrawDetailsAction(Gdiplus::Graphics& graphics, const Gdiplus::RectF& box,
                       const std::wstring_view label, const Gdiplus::Color accent,
                       Gdiplus::Font& font, const float s, const BYTE fill_alpha = 46) {
    Gdiplus::GraphicsPath plate;
    AddRoundedRectangle(plate, box, 3.0F * s);
    Gdiplus::SolidBrush fill(
        Gdiplus::Color(fill_alpha, accent.GetR(), accent.GetG(), accent.GetB()));
    graphics.FillPath(&fill, &plate);
    Gdiplus::Pen edge(Gdiplus::Color(200, accent.GetR(), accent.GetG(), accent.GetB()), 1.0F * s);
    graphics.DrawPath(&edge, &plate);
    DrawText(graphics, std::wstring(label), box, font, Gdiplus::Color(245, 245, 248, 252),
             Gdiplus::StringAlignmentCenter);
}

// Typographic layout, one line, cut with an ellipsis: what a name and the
// figure beside it are both measured and drawn with, so the two sit a fixed
// gap apart. The default format pads each string by a sixth of an em and
// measures CJK fallback differently from how it draws it.
// GDI+ formats cannot be copied, so this one is a type that builds itself.
struct PlainFormat : Gdiplus::StringFormat {
    PlainFormat() : Gdiplus::StringFormat(Gdiplus::StringFormat::GenericTypographic()) {
        SetFormatFlags(GetFormatFlags() | Gdiplus::StringFormatFlagsNoWrap |
                       Gdiplus::StringFormatFlagsMeasureTrailingSpaces);
        SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);
        SetLineAlignment(Gdiplus::StringAlignmentCenter);
    }
};

// The plain layout for a path: too long, it loses its middle and keeps its
// start and as much of its last folder as fits.
struct PathFormat : PlainFormat {
    PathFormat() { SetTrimming(Gdiplus::StringTrimmingEllipsisPath); }
};

// A string's advance, in the plain layout.
float TextWidth(Gdiplus::Graphics& graphics, const std::wstring& text, Gdiplus::Font& font) {
    if (text.empty()) return 0.0F;
    const PlainFormat format;
    Gdiplus::RectF measured;
    graphics.MeasureString(text.c_str(), -1, &font, Gdiplus::PointF(0.0F, 0.0F), &format,
                           &measured);
    return measured.Width;
}

// Left-aligned text in the plain layout, centred on its row.
void DrawPlain(Gdiplus::Graphics& graphics, const std::wstring& text, const Gdiplus::RectF& bounds,
               Gdiplus::Font& font, const Gdiplus::Color color) {
    const PlainFormat format;
    Gdiplus::SolidBrush brush(color);
    graphics.DrawString(text.c_str(), -1, &font, bounds, &format, &brush);
}

// Where DrawPlain's text ends, as GDI+ lays it out. MeasureString does not
// say: with grid-fitted hinting at small sizes its width differed from the
// drawn one by several pixels -- wider for Latin, narrower for CJK -- and the
// figure placed after a name drifted from row to row. The character ranges
// are measured by the same layout that draws.
float DrawnRight(Gdiplus::Graphics& graphics, const std::wstring& text,
                 const Gdiplus::RectF& bounds, Gdiplus::Font& font) {
    if (text.empty()) return bounds.X;
    PlainFormat format;
    const Gdiplus::CharacterRange range(0, static_cast<INT>(text.size()));
    format.SetMeasurableCharacterRanges(1, &range);
    Gdiplus::Region region;
    Gdiplus::RectF box;
    if (graphics.MeasureCharacterRanges(text.c_str(), -1, &font, bounds, &format, 1, &region) !=
            Gdiplus::Ok ||
        region.GetBounds(&box, &graphics) != Gdiplus::Ok) {
        return bounds.GetRight();
    }
    return std::min(box.GetRight(), bounds.GetRight());
}

// "name (count)" with the count in its own ink. The two are one string laid
// out once, and two clips colour the parts, so the count sits exactly where
// GDI+ puts it. Measured and drawn apart, the count crept into the name the
// longer the name was -- several pixels at 250 % even without grid fitting
// (2026-11-13). A name too long for the box keeps the count and loses its
// own end to an ellipsis instead.
void DrawNameWithCount(Gdiplus::Graphics& graphics, const std::wstring& name,
                       const std::wstring& count, const Gdiplus::RectF& bounds, Gdiplus::Font& font,
                       const Gdiplus::Color name_color, const Gdiplus::Color count_color,
                       const float gap) {
    const std::wstring whole = name + L" " + count;
    // The count's width as the layout that draws it lays it out: measured by
    // MeasureString it came out narrow enough that the count's own box cut it
    // to "(…" at 250 %.
    const float count_width =
        DrawnRight(graphics, count, {0.0F, bounds.Y, 100'000.0F, bounds.Height}, font) + 1.0F;
    // Whether the whole string fits, from its width laid out with no limit.
    // Asked of the box itself the answer was wrong both ways: a trimmed
    // string ends short of the edge by its ellipsis, and the count's range
    // then measures the ellipsis as if it were the count.
    const float whole_width =
        DrawnRight(graphics, whole, {0.0F, bounds.Y, 100'000.0F, bounds.Height}, font);
    PlainFormat format;
    const Gdiplus::CharacterRange range(static_cast<INT>(name.size() + 1),
                                        static_cast<INT>(count.size()));
    format.SetMeasurableCharacterRanges(1, &range);
    Gdiplus::Region count_region;
    const bool whole_fits =
        whole_width <= bounds.Width - 1.0F &&
        graphics.MeasureCharacterRanges(whole.c_str(), -1, &font, bounds, &format, 1,
                                        &count_region) == Gdiplus::Ok;
    if (whole_fits) {
        Gdiplus::Region saved;
        graphics.GetClip(&saved);
        graphics.ExcludeClip(&count_region);
        DrawPlain(graphics, whole, bounds, font, name_color);
        graphics.SetClip(&saved);
        graphics.IntersectClip(&count_region);
        DrawPlain(graphics, whole, bounds, font, count_color);
        graphics.SetClip(&saved);
        return;
    }
    const Gdiplus::RectF name_box(bounds.X, bounds.Y,
                                  std::max(0.0F, bounds.Width - count_width - gap), bounds.Height);
    DrawPlain(graphics, name, name_box, font, name_color);
    DrawPlain(graphics, count,
              {DrawnRight(graphics, name, name_box, font) + gap, bounds.Y, count_width + gap,
               bounds.Height},
              font, count_color);
}

// The Host View's verdict colours: the dashboard's green, amber and red, and a
// grey for a host that cannot be assessed.
Gdiplus::Color VerdictColor(const host_view::Verdict verdict) {
    switch (verdict) {
        case host_view::Verdict::Normal:
            return Gdiplus::Color(255, 75, 214, 139);
        case host_view::Verdict::Attention:
            return Gdiplus::Color(255, 255, 184, 72);
        case host_view::Verdict::Alert:
            return Gdiplus::Color(255, 255, 91, 94);
        case host_view::Verdict::Unknown:
            break;
    }
    return Gdiplus::Color(255, 150, 162, 178);
}

// The verdict as a shape as well as a colour, so it reads without colour: a
// dot, a triangle, a crossed dot, a ring. In pixels.
void DrawVerdictMark(Gdiplus::Graphics& graphics, const host_view::Verdict verdict, const float cx,
                     const float cy, const float d, const float s) {
    const Gdiplus::Color color = VerdictColor(verdict);
    Gdiplus::SolidBrush fill(color);
    const Gdiplus::Color ink(255, 28, 32, 40);
    const float r = d / 2.0F;
    switch (verdict) {
        case host_view::Verdict::Normal:
            graphics.FillEllipse(&fill, cx - r, cy - r, d, d);
            break;
        case host_view::Verdict::Attention: {
            const Gdiplus::PointF corners[]{{cx, cy - r * 1.05F},
                                            {cx + r * 1.1F, cy + r * 0.85F},
                                            {cx - r * 1.1F, cy + r * 0.85F}};
            graphics.FillPolygon(&fill, corners, 3);
            Gdiplus::Pen bar(ink, 1.3F * s);
            graphics.DrawLine(&bar, cx, cy - r * 0.35F, cx, cy + r * 0.25F);
            Gdiplus::SolidBrush dot(ink);
            graphics.FillEllipse(&dot, cx - 0.65F * s, cy + r * 0.45F, 1.3F * s, 1.3F * s);
            break;
        }
        case host_view::Verdict::Alert: {
            graphics.FillEllipse(&fill, cx - r, cy - r, d, d);
            Gdiplus::Pen cross(ink, 1.4F * s);
            cross.SetStartCap(Gdiplus::LineCapRound);
            cross.SetEndCap(Gdiplus::LineCapRound);
            const float a = r * 0.42F;
            graphics.DrawLine(&cross, cx - a, cy - a, cx + a, cy + a);
            graphics.DrawLine(&cross, cx - a, cy + a, cx + a, cy - a);
            break;
        }
        case host_view::Verdict::Unknown: {
            Gdiplus::Pen ring(color, 1.4F * s);
            graphics.DrawEllipse(&ring, cx - r + 0.7F * s, cy - r + 0.7F * s, d - 1.4F * s,
                                 d - 1.4F * s);
            break;
        }
    }
}

// The pager: one pill with a filled triangle at each end and the place
// between, unlike back's stroked chevron on its own plate.
void DrawPager(Gdiplus::Graphics& graphics, const Gdiplus::RectF& box, const std::wstring& text,
               Gdiplus::Font& font, const float s) {
    Gdiplus::GraphicsPath plate;
    AddRoundedRectangle(plate, box, box.Height / 2.0F);
    Gdiplus::SolidBrush fill(Gdiplus::Color(30, 203, 215, 231));
    graphics.FillPath(&fill, &plate);
    Gdiplus::Pen edge(Gdiplus::Color(70, 203, 215, 231), 1.0F * s);
    graphics.DrawPath(&edge, &plate);
    Gdiplus::SolidBrush ink(Gdiplus::Color(235, 224, 235, 248));
    const float cy = box.Y + box.Height / 2.0F;
    const float h = 3.6F * s;
    const float lx = box.X + 9.0F * s;
    const float rx = box.GetRight() - 9.0F * s;
    const Gdiplus::PointF left[]{
        {lx - h * 0.6F, cy}, {lx + h * 0.6F, cy - h}, {lx + h * 0.6F, cy + h}};
    const Gdiplus::PointF right[]{
        {rx + h * 0.6F, cy}, {rx - h * 0.6F, cy - h}, {rx - h * 0.6F, cy + h}};
    graphics.FillPolygon(&ink, left, 3);
    graphics.FillPolygon(&ink, right, 3);
    DrawText(graphics, text, box, font, Gdiplus::Color(245, 245, 248, 252),
             Gdiplus::StringAlignmentCenter);
}

std::wstring HostRecordLabel(const compact::Metric metric) {
    switch (metric) {
        case compact::Metric::Temperature:
            return std::wstring(localization::Select(L"溫度", L"Temp"));
        case compact::Metric::Power:
            return std::wstring(localization::Select(L"功率", L"Power"));
        case compact::Metric::Vram:
            return L"VRAM %";
        case compact::Metric::Gpu:
            return L"GPU %";
        case compact::Metric::Cpu:
            return L"CPU %";
        case compact::Metric::Ram:
            return L"RAM";
        case compact::Metric::Fps:
            return L"FPS";
        case compact::Metric::Network:
            return std::wstring(localization::Select(L"網路", L"NET"));
        case compact::Metric::Hosts:
            break;
    }
    return {};
}

std::wstring HostRecordValue(const compact::Metric metric, const peer::RecordState& record) {
    if (!record.value) return L"—";
    const float value = *record.value;
    switch (metric) {
        case compact::Metric::Temperature:
            return std::format(L"{:.0f} °C", value);
        case compact::Metric::Power:
            return std::format(L"{:.0f} W", value);
        case compact::Metric::Fps:
            return std::format(L"{:.1f}", value);
        case compact::Metric::Network: {
            constexpr double kMiB = 1024.0 * 1024.0;
            const double sent = record.value2 ? *record.value2 : 0.0;
            return std::format(L"{:.1f}↓ {:.1f}↑", value / kMiB, sent / kMiB);
        }
        default:
            break;
    }
    return std::format(L"{:.0f}%", value);
}

// One line of pieces, left to right, each in its own face and colour.
struct Piece {
    std::wstring text;
    Gdiplus::Font* font;
    Gdiplus::Color color;
};

void DrawPieces(Gdiplus::Graphics& graphics, const std::vector<Piece>& pieces, float x,
                const float y, const float right, const float height) {
    for (const Piece& piece : pieces) {
        if (x >= right) break;
        DrawPlain(graphics, piece.text, {x, y, right - x, height}, *piece.font, piece.color);
        x += TextWidth(graphics, piece.text, *piece.font);
    }
}

}  // namespace

// One paired host's page, in dip like Details: the title with back, the host
// and the pager; a chip for every paired host; its link, how it reads, its
// version; then the last state it sent, one bar a record the reader has
// placed, grey when the host is no longer heard.
void OsdOverlay::DrawHostView(Gdiplus::Graphics& graphics, const Layout& layout) const {
    if (!host_view_peer_ || hosts_.all.empty()) return;
    const float s = layout.scale;
    const std::size_t count = hosts_.all.size();
    const std::size_t current = host_view::IndexOf(hosts_.all, *host_view_peer_);
    const host_view::Host& host = hosts_.all[current];
    const host_view::Assessment assessment = host_view::Assess(host);
    const Gdiplus::Color verdict_color = VerdictColor(assessment.verdict);
    const bool present = host.Present();
    const peer::HostState* state = host.state ? &*host.state : nullptr;
    const auto g = host_view::MakeGeometry(static_cast<float>(layout.width) / s,
                                           static_cast<float>(layout.height) / s, count);
    const auto px = [s](const float x, const float y, const float w, const float h) {
        return Gdiplus::RectF(x * s, y * s, w * s, h * s);
    };
    const auto rect = [s](const host_view::Box& box) {
        return Gdiplus::RectF(box.x * s, box.y * s, box.width * s, box.height * s);
    };

    const Gdiplus::Color white(245, 245, 248, 252);
    const Gdiplus::Color muted(170, 205, 214, 226);
    const Gdiplus::Color gone = VerdictColor(host_view::Verdict::Unknown);
    const Gdiplus::Color amber = VerdictColor(host_view::Verdict::Attention);
    const Gdiplus::Color red = VerdictColor(host_view::Verdict::Alert);

    Gdiplus::FontFamily family(L"Segoe UI");
    const auto face = [&](const float em_dip, const INT style) {
        return Gdiplus::Font(&family, em_dip * s, style, Gdiplus::UnitPixel);
    };
    Gdiplus::Font title_font = face(details::kTitleEmDip, Gdiplus::FontStyleBold);
    Gdiplus::Font pager_font = face(10.5F, Gdiplus::FontStyleBold);
    Gdiplus::Font body_font = face(11.5F, Gdiplus::FontStyleRegular);
    Gdiplus::Font body_bold = face(11.5F, Gdiplus::FontStyleBold);
    Gdiplus::Font note_font = face(10.0F, Gdiplus::FontStyleRegular);
    Gdiplus::Font heading_font = face(details::kHeadingEmDip, Gdiplus::FontStyleBold);
    Gdiplus::Font record_font = face(12.0F, Gdiplus::FontStyleBold);
    Gdiplus::Font value_font = face(12.5F, Gdiplus::FontStyleBold);

    const Gdiplus::TextRenderingHint hint = graphics.GetTextRenderingHint();
    graphics.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAlias);

    // The title.
    DrawDetailsBack(graphics, rect(g.back), s);
    DrawPager(graphics, rect(g.pager), std::format(L"{} / {}", current + 1, count), pager_font, s);
    DrawVerdictMark(graphics, assessment.verdict, (g.title.x + 5.5F) * s,
                    (g.title.y + g.title.height / 2.0F) * s, 11.0F * s, s);
    DrawPlain(
        graphics, host.name,
        px(g.title.x + 16.0F, g.title.y, std::max(0.0F, g.title.width - 16.0F), g.title.height),
        title_font, white);

    // The strip: every paired host, in the reader's order, as it reads.
    for (std::size_t i = 0; i < count; ++i) {
        const host_view::Verdict verdict = host_view::Assess(hosts_.all[i]).verdict;
        const Gdiplus::Color color = VerdictColor(verdict);
        const bool here = i == current;
        const Gdiplus::RectF box = rect(host_view::ChipAt(g, i, here));
        Gdiplus::GraphicsPath path;
        AddRoundedRectangle(path, box, box.Height / 2.0F);
        if (verdict == host_view::Verdict::Unknown) {
            Gdiplus::Pen ring(WithAlpha(color, here ? 255 : 170), 1.2F * s);
            graphics.DrawPath(&ring, &path);
        } else {
            Gdiplus::SolidBrush brush(WithAlpha(color, here ? 255 : 150));
            graphics.FillPath(&brush, &path);
        }
        if (here) {
            Gdiplus::RectF outer = box;
            outer.Inflate(1.6F * s, 1.6F * s);
            Gdiplus::GraphicsPath outline;
            AddRoundedRectangle(outline, outer, outer.Height / 2.0F);
            Gdiplus::Pen edge(Gdiplus::Color(235, 245, 248, 252), 1.2F * s);
            graphics.DrawPath(&edge, &outline);
        }
    }

    const float label_width =
        localization::Current() == localization::UiLanguage::English ? 44.0F : 32.0F;
    const float label_x = g.left + 4.0F;
    const float value_x = label_x + label_width + 13.0F;
    const float line = 17.0F;
    const float second = 14.0F;
    const auto label = [&](const std::wstring_view text, const float at) {
        DrawPlain(graphics, std::wstring(text), px(label_x, at, label_width, line), heading_font,
                  muted);
    };
    float y = g.body_top;

    // The link.
    {
        label(localization::Select(L"連線", L"Link"), y);
        host_view::Verdict shape = host_view::Verdict::Normal;
        Gdiplus::Color color = VerdictColor(shape);
        std::wstring presence;
        std::wstring after;
        switch (host.presence) {
            case peer::Presence::Online:
                presence = localization::Select(L"在線", L"Online");
                if (host.heard_for_s) {
                    after = localization::Format(L" · 已連線 {}", L" · connected {}",
                                                 host_view::Duration(*host.heard_for_s));
                }
                break;
            case peer::Presence::Dim:
                shape = host_view::Verdict::Attention;
                color = amber;
                presence = localization::Format(L"延遲 {} 秒", L"Late {} s", host.silent_s);
                break;
            case peer::Presence::Lost:
                shape = host_view::Verdict::Alert;
                color = red;
                presence = localization::Format(L"失聯 {}", L"Lost {}",
                                                host_view::Duration(host.silent_s));
                after = localization::Select(L" · 沒有告別", L" · no goodbye");
                break;
            case peer::Presence::Offline:
                shape = host_view::Verdict::Unknown;
                color = gone;
                presence = localization::Select(L"離線", L"Offline");
                if (host.goodbye_clock_s) {
                    after = localization::Format(L" · {} 告別", L" · goodbye at {}",
                                                 host_view::ClockText(*host.goodbye_clock_s));
                }
                break;
            case peer::Presence::NotHeard:
                shape = host_view::Verdict::Unknown;
                color = gone;
                presence = localization::Select(L"還沒收到", L"Not heard yet");
                break;
        }
        DrawVerdictMark(graphics, shape, (value_x - 8.5F) * s, (y + line / 2.0F) * s, 8.0F * s, s);
        DrawPieces(graphics, {{presence, &body_bold, color}, {after, &body_font, muted}},
                   value_x * s, y * s, g.right * s, line * s);
        y += line;
        std::wstring detail =
            host.endpoint ? host_view::EndpointText(*host.endpoint)
                          : std::wstring(localization::Select(L"還不知道位址", L"No address yet"));
        if (present) {
            const std::uint64_t ago = std::max<std::uint64_t>(host.silent_s, 1);
            detail += localization::Format(L" · 最後收到 {} 秒前", L" · last heard {} s ago", ago);
        } else if (host.last_clock_s) {
            detail += localization::Format(L" · 最後收到 {}", L" · last heard {}",
                                           host_view::ClockText(*host.last_clock_s));
        }
        DrawPlain(graphics, detail, px(value_x, y, g.right - value_x, second), note_font, muted);
        y += second + 6.0F;
    }

    // How it reads: the verdict and why, on a plate in its colour.
    {
        const float top = y;
        const bool quiet = assessment.verdict == host_view::Verdict::Normal;
        const float plate_height =
            5.0F + line + static_cast<float>(assessment.reasons.size()) * line + 4.0F;
        Gdiplus::GraphicsPath plate;
        AddRoundedRectangle(plate, px(g.left, top, g.right - g.left, plate_height), 3.0F * s);
        Gdiplus::SolidBrush tint(WithAlpha(verdict_color, quiet ? 16 : 26));
        graphics.FillPath(&tint, &plate);
        Gdiplus::Pen edge(WithAlpha(verdict_color, quiet ? 60 : 110), 1.0F * s);
        graphics.DrawPath(&edge, &plate);
        y += 5.0F;
        label(localization::Select(L"評估", L"Health"), y);
        DrawVerdictMark(graphics, assessment.verdict, (value_x - 8.5F) * s, (y + line / 2.0F) * s,
                        9.0F * s, s);
        DrawPlain(graphics, assessment.badge, px(value_x, y, g.right - value_x, line), body_bold,
                  verdict_color);
        y += line;
        for (const std::wstring& reason : assessment.reasons) {
            DrawPlain(graphics, reason, px(value_x, y, g.right - value_x - 4.0F, line), body_font,
                      white);
            y += line;
        }
        y = top + plate_height + 6.0F;
    }

    // The version, against this machine's.
    {
        label(localization::Select(L"版本", L"Version"), y);
        std::vector<Piece> pieces;
        if (state != nullptr) {
            const auto& version = state->version;
            const auto& own = hosts_.own_version;
            pieces.push_back({host_view::VersionText(version), &body_bold, white});
            if (version == own) {
                pieces.push_back(
                    {std::wstring(localization::Select(L" · 與本機相同", L" · same as here")),
                     &body_font, muted});
            } else if (version < own) {
                pieces.push_back(
                    {localization::Format(L" · 比本機舊（{}）", L" · older than here ({})",
                                          host_view::VersionText(own)),
                     &body_font, amber});
            } else {
                pieces.push_back(
                    {std::wstring(localization::Select(L" · 比本機新", L" · newer than here")),
                     &body_font, muted});
            }
            if (host.updating) {
                pieces.push_back({std::wstring(localization::Select(L" · 更新中", L" · updating")),
                                  &body_font, muted});
            } else if (host.source_newer) {
                pieces.push_back({localization::Format(L" · 來源有 {}", L" · {} at its source",
                                                       host_view::VersionText(*host.source_newer)),
                                  &body_font, muted});
            }
        } else {
            pieces.push_back(
                {std::wstring(localization::Select(L"不知道", L"Unknown")), &body_font, muted});
        }
        DrawPieces(graphics, pieces, value_x * s, y * s, g.right * s, line * s);
        y += line + 6.0F;
    }

    // The readings' heading.
    {
        std::wstring heading(localization::Select(L"讀值", L"Readings"));
        std::wstring note;
        if (state != nullptr && !present && host.last_clock_s) {
            heading = localization::Format(L"最後讀值 · {}", L"Last readings · {}",
                                           host_view::ClockText(*host.last_clock_s));
            if (host.presence == peer::Presence::Lost) {
                note = localization::Format(L"失聯 {}", L"lost {}",
                                            host_view::Duration(host.silent_s));
            }
        }
        DrawPlain(graphics, heading, px(label_x, y, g.right - label_x, 15.0F), heading_font, muted);
        if (!note.empty()) {
            DrawText(graphics, note, px(g.left, y, g.right - g.left - 4.0F, 15.0F), note_font, red,
                     Gdiplus::StringAlignmentFar);
        }
        y += 16.0F;
    }

    if (state == nullptr) {
        DrawText(graphics,
                 std::wstring(localization::Select(L"還沒有任何讀值", L"No readings yet")),
                 px(g.left, y, g.right - g.left, std::max(30.0F, g.bottom - y)), body_font, muted,
                 Gdiplus::StringAlignmentCenter);
        graphics.SetTextRenderingHint(hint);
        return;
    }

    // One row a record the reader has placed: label, value, and the bar the
    // host's own Tiny draws, with its tick.
    const std::vector<compact::Metric> metrics = osd_hosts::LaneMetrics(CurrentPlacement());
    const float rows = static_cast<float>(std::max<std::size_t>(metrics.size(), 1));
    const float row_height = std::clamp((g.bottom - y) / rows, 18.0F, 38.0F);
    const float label_span = 68.0F;
    const float value_span = 70.0F;
    const float bar_x = g.left + label_span + value_span + 10.0F;
    const float bar_width = std::max(0.0F, g.right - 6.0F - bar_x);
    for (const compact::Metric metric : metrics) {
        const peer::Record which = hosts::ToWire(metric);
        const peer::RecordState& record = state->records[static_cast<std::size_t>(which)];
        const bool raised = host_view::ShowsRaised(which, record);
        const float h = row_height - 2.0F;
        Gdiplus::SolidBrush plate(
            Gdiplus::Color(compact::BackgroundAlpha(12, background_opacity_), 255, 255, 255));
        graphics.FillRectangle(&plate, px(g.left, y, g.right - g.left, h));
        const bool has = record.value.has_value() || record.level.has_value();
        const Gdiplus::Color accent = present ? Accent(metric) : gone;
        DrawText(graphics, HostRecordLabel(metric), px(g.left + 6.0F, y, label_span - 6.0F, h),
                 record_font, has ? accent : WithAlpha(accent, 120), Gdiplus::StringAlignmentNear);
        DrawText(graphics, HostRecordValue(metric, record),
                 px(g.left + label_span, y, value_span, h), value_font,
                 present && has ? white : muted, Gdiplus::StringAlignmentFar);
        const float track_height = std::min(9.0F, h * 0.34F);
        const float track_y = y + (h - track_height) / 2.0F;
        const Gdiplus::RectF track = px(bar_x, track_y, bar_width, track_height);
        Gdiplus::GraphicsPath track_path;
        AddRoundedRectangle(track_path, track, track.Height / 2.0F);
        Gdiplus::SolidBrush track_fill(WithAlpha(accent, 30));
        graphics.FillPath(&track_fill, &track_path);
        if (record.level) {
            const float level = std::clamp(*record.level, 0.0F, 1.0F);
            const Gdiplus::RectF filled =
                px(bar_x, track_y, std::max(track_height, level * bar_width), track_height);
            Gdiplus::GraphicsPath fill_path;
            AddRoundedRectangle(fill_path, filled, filled.Height / 2.0F);
            Gdiplus::Color ink = WithAlpha(accent, raised ? 245 : 170);
            if (!present) ink = WithAlpha(gone, 130);
            Gdiplus::SolidBrush fill(ink);
            graphics.FillPath(&fill, &fill_path);
            if (raised && present) {
                Gdiplus::Pen outline(WithAlpha(accent, 235), 1.0F * s);
                graphics.DrawPath(&outline, &track_path);
            }
        }
        if (record.tick) {
            const float tick_x = bar_x + std::clamp(*record.tick, 0.0F, 1.0F) * bar_width;
            Gdiplus::Pen tick(Gdiplus::Color(present ? 210 : 120, 235, 240, 248), 1.3F * s);
            graphics.DrawLine(&tick, tick_x * s, (track_y - 3.0F) * s, tick_x * s,
                              (track_y + track_height + 3.0F) * s);
        }
        y += row_height;
    }
    graphics.SetTextRenderingHint(hint);
}

// Task Manager's Processes tab at the OSD's size: one row an app, its five
// figures each shaded by its share of the whole, sorted by the column Details
// was opened on or the heading clicked since.
void OsdOverlay::DrawDetails(Gdiplus::Graphics& graphics, const Layout& layout,
                             const telemetry::Sample* reading) const {
    if (!details_record_) return;
    const float s = layout.scale;
    const topapp::Column sort = *details_record_;
    const auto geometry = details::MakeGeometry(static_cast<float>(layout.width) / s,
                                                static_cast<float>(layout.height) / s,
                                                static_cast<int>(topapp::kDetailsRows));
    const auto px = [s](const details::Box& box) {
        return Gdiplus::RectF(box.x * s, box.y * s, box.width * s, box.height * s);
    };
    const Gdiplus::Color white(245, 245, 248, 252);
    const Gdiplus::Color muted(170, 205, 214, 226);
    const Gdiplus::Color sort_accent = Accent(MetricOf(sort));

    Gdiplus::FontFamily family(L"Segoe UI");
    const auto face = [&](const float em_dip, const INT style) {
        return Gdiplus::Font(&family, em_dip * s, style, Gdiplus::UnitPixel);
    };
    Gdiplus::Font title_font = face(details::kTitleEmDip, Gdiplus::FontStyleBold);
    Gdiplus::Font reading_font = face(details::kReadingEmDip, Gdiplus::FontStyleBold);
    Gdiplus::Font heading_font = face(details::kHeadingEmDip, Gdiplus::FontStyleBold);
    Gdiplus::Font row_font = face(details::kRowEmDip, Gdiplus::FontStyleRegular);
    Gdiplus::Font footer_font = face(details::kFooterEmDip, Gdiplus::FontStyleRegular);
    Gdiplus::Font action_font = face(details::kActionEmDip, Gdiplus::FontStyleBold);

    // The title: back at its start, the control at its end when there is one
    // -- the selection's End or Force, else the column's own action -- the
    // column and its own reading between.
    DrawDetailsBack(graphics, px(geometry.back), s);
    const details::Action control = DetailsControl();
    if (control != details::Action::None) {
        const bool ends = details::Ends(control);
        const bool armed = ends && details_armed_until_ != 0;
        Gdiplus::Color accent = sort_accent;
        BYTE fill_alpha = 46;
        if (ends && end_job_.Busy()) {
            // A job still running from before: one at a time.
            accent = muted;
        } else if (ends) {
            accent = Gdiplus::Color(255, 255, 91, 94);
            if (armed) fill_alpha = 170;
        }
        DrawDetailsAction(graphics, px(geometry.action), DetailsActionLabel(control, armed), accent,
                          action_font, s, fill_alpha);
    }
    const std::wstring label = DetailsLabel(sort);
    Gdiplus::RectF title = px(geometry.title);
    // Without a control its place is the title's: the reading ends at the
    // margin instead of short of an empty space.
    if (control == details::Action::None) title.Width = px(geometry.action).GetRight() - title.X;
    DrawRuns(graphics,
             {{label, sort_accent},
              {std::wstring(localization::Select(L" · 前 10 名", L" · Top 10")), white}},
             title, title_font, Gdiplus::StringAlignmentNear);
    std::wstring figure;
    if (sort == topapp::Column::Ram) {
        if (ram_history_ != nullptr && !ram_history_->Samples().empty() &&
            ram_history_->Samples().back().physical_percent) {
            figure = std::format(L"{:.0f}%", *ram_history_->Samples().back().physical_percent);
        }
    } else if (sort == topapp::Column::Network) {
        // The NET lane's reading, in its form: received then sent.
        const auto* last = net_history_ != nullptr ? net_history_->Latest() : nullptr;
        if (last != nullptr && last->received_bytes_per_second && last->sent_bytes_per_second) {
            figure =
                std::format(L"{}↓ {}↑ MB/s", details::FormatRate(*last->received_bytes_per_second),
                            details::FormatRate(*last->sent_bytes_per_second));
        }
    } else if (reading != nullptr) {
        const auto& value = sort == topapp::Column::Gpu    ? reading->gpu_utilization_percent
                            : sort == topapp::Column::Vram ? reading->vram_utilization_percent
                                                           : reading->cpu_utilization_percent;
        if (value) figure = std::format(L"{:.0f}%", *value);
        if (sort == topapp::Column::Vram && value && reading->vram_used_gib) {
            figure += std::format(L" · {:.1f} GiB", *reading->vram_used_gib);
        }
    }
    if (!figure.empty()) {
        DrawText(graphics, figure, title, reading_font, white, Gdiplus::StringAlignmentFar);
    }

    // The headings, the sorted one in its accent with a down arrow. The App
    // heading names what its column shows, brighter when it is not the name.
    DrawText(graphics, std::wstring(NameHeading(details_view_)),
             {px(geometry.name).X + 4.0F * s, px(geometry.name).Y, px(geometry.name).Width,
              px(geometry.name).Height},
             heading_font, details_view_ == details::NameView::Name ? muted : white,
             Gdiplus::StringAlignmentNear);
    for (std::size_t c = 0; c < topapp::kColumnCount; ++c) {
        const auto column = static_cast<topapp::Column>(c);
        Gdiplus::RectF box = px(geometry.columns[c]);
        const bool sorted = column == sort;
        if (sorted) {
            Gdiplus::SolidBrush tint(
                Gdiplus::Color(40, sort_accent.GetR(), sort_accent.GetG(), sort_accent.GetB()));
            graphics.FillRectangle(&tint, box);
        }
        Gdiplus::RectF text = box;
        text.Width -= 4.0F * s;
        const std::wstring heading = DetailsHeading(column);
        DrawText(graphics, heading, text, heading_font, sorted ? sort_accent : muted,
                 Gdiplus::StringAlignmentFar);
        if (sorted) {
            const float right =
                text.GetRight() - TextWidth(graphics, heading, heading_font) - 3.0F * s;
            const float middle = box.Y + box.Height / 2.0F;
            const Gdiplus::PointF arrow[]{{right - 5.0F * s, middle - 1.5F * s},
                                          {right, middle - 1.5F * s},
                                          {right - 2.5F * s, middle + 1.5F * s}};
            Gdiplus::SolidBrush ink(sort_accent);
            graphics.FillPolygon(&ink, arrow, 3);
        }
    }
    const float rule_y = (geometry.name.Bottom() + 0.5F) * s;
    Gdiplus::Pen rule(Gdiplus::Color(60, 203, 215, 231), 1.0F * s);
    graphics.DrawLine(&rule, px(geometry.name).X, rule_y,
                      px(geometry.columns[topapp::kColumnCount - 1]).GetRight(), rule_y);

    // The rows, or why there are none.
    const auto& table = details_;
    std::wstring empty;
    std::vector<std::size_t> rows;
    const std::uint32_t bit = topapp::Bit(sort);
    if (!table) {
        empty = localization::Select(L"量測中…", L"Measuring…");
    } else if (table->paused) {
        empty = localization::Select(L"取樣暫停：超過 CPU 預算，稍後再試",
                                     L"Sampling paused: over its CPU budget, trying again soon");
    } else if ((table->available & bit) == 0 && sort == topapp::Column::Network) {
        empty = localization::Select(L"無法啟動網路追蹤：需要系統管理員權限",
                                     L"No network trace: it needs Administrator");
    } else if ((table->available & bit) == 0) {
        empty = localization::Select(L"沒有 GPU 計數器：沒有 GPU，或不只一張 NVIDIA",
                                     L"No GPU counters: no GPU, or more than one NVIDIA");
    } else if ((table->measured & bit) == 0) {
        empty = localization::Select(L"量測中…", L"Measuring…");
    } else {
        // As a double-click or the pointer finds them.
        rows = details::Listed(&*table, sort, geometry.rows);
        if (rows.empty()) {
            empty = localization::Format(L"目前沒有 app 用到 {}", L"No app is using {} right now",
                                         label);
        }
    }
    // The row naming the selected process, wherever this table put it.
    const int selected_place = details_selected_ && !rows.empty()
                                   ? details::PlaceOf(*table, rows, *details_selected_)
                                   : -1;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const topapp::DetailsRow& row = table->rows[rows[i]];
        const Gdiplus::RectF line = px(details::RowAt(geometry, static_cast<int>(i)));
        if (i % 2 == 1) {
            Gdiplus::SolidBrush zebra(
                Gdiplus::Color(compact::BackgroundAlpha(10, background_opacity_), 203, 215, 231));
            graphics.FillRectangle(&zebra, line);
        }
        // The row the footer is about.
        if (static_cast<int>(i) == details_hover_) {
            Gdiplus::SolidBrush lit(Gdiplus::Color(30, 203, 215, 231));
            graphics.FillRectangle(&lit, line);
        }
        // The selected row: outlined in the column's accent, inside its own
        // band so the rows above and below keep theirs.
        if (static_cast<int>(i) == selected_place) {
            Gdiplus::SolidBrush tint(
                Gdiplus::Color(26, sort_accent.GetR(), sort_accent.GetG(), sort_accent.GetB()));
            graphics.FillRectangle(&tint, line);
            Gdiplus::Pen edge(
                Gdiplus::Color(230, sort_accent.GetR(), sort_accent.GetG(), sort_accent.GetB()),
                1.5F * s);
            graphics.DrawRectangle(&edge, line.X + 0.75F * s, line.Y + 0.75F * s,
                                   line.Width - 1.5F * s, line.Height - 1.5F * s);
        }
        for (std::size_t c = 0; c < topapp::kColumnCount; ++c) {
            const auto figure_column = static_cast<topapp::Column>(c);
            const Gdiplus::RectF column = px(geometry.columns[c]);
            const Gdiplus::RectF cell(column.X + 1.0F * s, line.Y + 1.0F * s,
                                      column.Width - 2.0F * s, line.Height - 2.0F * s);
            const auto& value = row.values[c];
            std::wstring text;
            if (value) {
                const float heat = details::Heat(*value, table->totals[c]);
                if (heat > 0.0F) {
                    const Gdiplus::Color accent = Accent(MetricOf(figure_column));
                    const auto alpha = static_cast<BYTE>(std::clamp(
                        8.0F + heat * (figure_column == sort ? 160.0F : 115.0F), 0.0F, 255.0F));
                    Gdiplus::SolidBrush shade(
                        Gdiplus::Color(alpha, accent.GetR(), accent.GetG(), accent.GetB()));
                    graphics.FillRectangle(&shade, cell);
                }
                text = details::FormatValue(figure_column, *value);
            } else {
                // Not measurable here, or not yet.
                text = (table->available & topapp::Bit(figure_column)) == 0 ? L"—" : L"…";
            }
            Gdiplus::RectF ink = column;
            ink.Y = line.Y;
            ink.Height = line.Height;
            ink.Width -= 4.0F * s;
            DrawText(graphics, text, ink, row_font, value ? white : muted,
                     Gdiplus::StringAlignmentFar);
        }
        // The name, or the view the heading chose (details::NameFor), cut
        // with an ellipsis rather than running into the figures; an app of
        // several processes says how many, as Task Manager does: "Microsoft
        // Edge (31)", the count in the muted ink.
        const Gdiplus::RectF name_column = px(geometry.name);
        const float left = name_column.X + 4.0F * s;
        const float room = name_column.GetRight() - 4.0F * s - left;
        const Gdiplus::RectF name_box(left, line.Y, room, line.Height);
        const details::RowName shown = details::NameFor(row, sort, details_view_);
        const Gdiplus::Color ink = shown.muted ? muted : white;
        // Without grid fitting: hinted to whole pixels, small text is laid out
        // narrower than any measurement says, by more the longer the name.
        const Gdiplus::TextRenderingHint hint = graphics.GetTextRenderingHint();
        graphics.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAlias);
        if (row.processes > 1) {
            DrawNameWithCount(graphics, shown.text, std::format(L"({})", row.processes), name_box,
                              row_font, ink, muted, 3.0F * s);
        } else {
            DrawPlain(graphics, shown.text, name_box, row_font, ink);
        }
        graphics.SetTextRenderingHint(hint);
    }
    if (!empty.empty()) {
        const Gdiplus::RectF first = px(details::RowAt(geometry, 0));
        DrawText(graphics, empty, {first.X, first.Y, first.Width, first.Height * 2.0F}, row_font,
                 muted, Gdiplus::StringAlignmentCenter);
    }

#ifdef GTG_FEATURE_CKP
    const details::WorkLine* work_hovered =
        DrawWorkBlock(graphics, s, geometry, sort, table ? &*table : nullptr);
#endif

    // The footer: the hovered row's process and where it works, its path cut
    // in the middle, or with no row hovered the selected process -- the one
    // End would end; otherwise how much was read, and how often, and when the
    // network trace dropped events, that its column is short by them.
    const topapp::Representative* hovered = nullptr;
    if (details_hover_ >= 0 && static_cast<std::size_t>(details_hover_) < rows.size()) {
        hovered = &table->rows[rows[static_cast<std::size_t>(details_hover_)]]
                       .representatives[static_cast<std::size_t>(sort)];
        if (hovered->pid == 0) hovered = nullptr;
    }
    std::wstring lead;
    const std::wstring* directory = nullptr;
    if (hovered != nullptr) {
        lead = details::HoverLead(*hovered);
        directory = &hovered->directory;
    } else if (selected_place >= 0) {
        lead = details::SelectionLead(*details_selected_);
        directory = &details_selected_->directory;
    }
#ifdef GTG_FEATURE_CKP
    // A hovered job line: which job it is, as cmdkeeper names it.
    if (work_hovered != nullptr) {
        DrawText(graphics, details::WorkHover(*work_hovered), px(geometry.footer), footer_font,
                 muted, Gdiplus::StringAlignmentNear);
        return;
    }
#endif
    if (!lead.empty()) {
        const Gdiplus::RectF box = px(geometry.footer);
        const Gdiplus::TextRenderingHint hint = graphics.GetTextRenderingHint();
        graphics.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAlias);
        DrawPlain(graphics, lead, box, footer_font, muted);
        if (!directory->empty()) {
            const float start = DrawnRight(graphics, lead, box, footer_font);
            const PathFormat format;
            Gdiplus::SolidBrush brush(white);
            graphics.DrawString(directory->c_str(), -1, &footer_font,
                                {start, box.Y, std::max(0.0F, box.GetRight() - start), box.Height},
                                &format, &brush);
        }
        graphics.SetTextRenderingHint(hint);
    } else if (table && !table->paused) {
        std::wstring footer = localization::Format(
            L"{} 個處理程序 · 每秒更新", L"{} processes · every second", table->processes);
        if (table->network_lost > 0) {
            footer += localization::Format(L" · 網路漏計 {} 筆", L" · {} network events lost",
                                           table->network_lost);
        }
        DrawText(graphics, footer, px(geometry.footer), footer_font, muted,
                 Gdiplus::StringAlignmentNear);
    }
}

#ifdef GTG_FEATURE_CKP
// cmdkeeper's live jobs under the rows: a rule and a heading saying how many
// there are and how many did not fit, then a line per job -- a dot in its
// state's colour, its title, how long it has run, and its figures in the
// table's own columns. A job named for a record in alert is drawn raised in
// that record's accent. Nothing here is a control.
const details::WorkLine* OsdOverlay::DrawWorkBlock(Gdiplus::Graphics& graphics, const float s,
                                                   const details::Geometry& geometry,
                                                   const topapp::Column sort,
                                                   const topapp::Details* table) const {
    if (!work_.present) return nullptr;
    const auto block = details::MakeWorkBlock(geometry);
    if (!block) return nullptr;
    const auto px = [s](const details::Box& box) {
        return Gdiplus::RectF(box.x * s, box.y * s, box.width * s, box.height * s);
    };
    const Gdiplus::Color white(245, 245, 248, 252);
    const Gdiplus::Color muted(170, 205, 214, 226);
    Gdiplus::FontFamily family(L"Segoe UI");
    Gdiplus::Font heading_font(&family, details::kHeadingEmDip * s, Gdiplus::FontStyleBold,
                               Gdiplus::UnitPixel);
    Gdiplus::Font line_font(&family, details::kWorkEmDip * s, Gdiplus::FontStyleRegular,
                            Gdiplus::UnitPixel);

    const Gdiplus::RectF heading = px(block->heading);
    Gdiplus::Pen rule(Gdiplus::Color(60, 203, 215, 231), 1.0F * s);
    graphics.DrawLine(&rule, heading.X, heading.Y, heading.GetRight(), heading.Y);
    const std::vector<std::size_t> order = details::WorkOrder(work_, sort);
    const std::size_t count = order.size();
    const std::size_t shown = std::min(count, static_cast<std::size_t>(block->lines));
    std::wstring title;
    if (count == 0) {
        title = localization::Select(L"CKP · 沒有執行中的工作", L"CKP · no job running");
    } else if (shown < count) {
        title = localization::Format(L"CKP · {} 個工作 · {} 個未列出",
                                     L"CKP · {} jobs · {} not listed", count, count - shown);
    } else {
        title = localization::Format(L"CKP · {} 個工作", L"CKP · {} jobs", count);
    }
    DrawText(graphics, title,
             {heading.X + 4.0F * s, heading.Y, heading.Width - 4.0F * s, heading.Height},
             heading_font, muted, Gdiplus::StringAlignmentNear);

    const std::int64_t now_unix_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                         std::chrono::system_clock::now().time_since_epoch())
                                         .count();
    const Gdiplus::RectF name_column = px(geometry.name);
    const details::WorkLine* hovered = nullptr;
    for (std::size_t i = 0; i < shown; ++i) {
        const details::WorkLine& job = work_.lines[order[i]];
        const Gdiplus::RectF line = px(details::WorkLineAt(*block, static_cast<int>(i)));
        if (job.raised != 0) {
            for (std::size_t r = 0; r < topapp::kRecordCount; ++r) {
                const auto record = static_cast<topapp::Record>(r);
                if ((job.raised & topapp::Bit(record)) == 0) continue;
                const Gdiplus::Color accent = Accent(MetricOf(topapp::ColumnOf(record)));
                Gdiplus::SolidBrush band(
                    Gdiplus::Color(48, accent.GetR(), accent.GetG(), accent.GetB()));
                graphics.FillRectangle(&band, line);
                Gdiplus::SolidBrush edge(accent);
                graphics.FillRectangle(&edge, line.X, line.Y, 2.0F * s, line.Height);
                break;
            }
        }
        if (static_cast<int>(i) == work_hover_) {
            hovered = &job;
            Gdiplus::SolidBrush lit(Gdiplus::Color(30, 203, 215, 231));
            graphics.FillRectangle(&lit, line);
        }

        // The state: ready green, running blue, starting or stopping amber,
        // found running outside cmdkeeper grey.
        Gdiplus::Color dot(255, 160, 172, 190);
        switch (job.state) {
            case ckp::JobState::Ready:
                dot = Gdiplus::Color(255, 92, 206, 132);
                break;
            case ckp::JobState::Running:
                dot = Gdiplus::Color(255, 110, 180, 255);
                break;
            case ckp::JobState::Starting:
            case ckp::JobState::Stopping:
                dot = Gdiplus::Color(255, 255, 184, 72);
                break;
            case ckp::JobState::Detected:
            case ckp::JobState::NotLive:
                break;
        }
        const float radius = 3.0F * s;
        const float cx = name_column.X + 8.0F * s;
        const float cy = line.Y + line.Height / 2.0F;
        Gdiplus::SolidBrush dot_brush(dot);
        graphics.FillEllipse(&dot_brush, cx - radius, cy - radius, radius * 2.0F, radius * 2.0F);

        // The title, then how long it has run at the name column's end.
        const float text_left = cx + radius + 5.0F * s;
        const float text_right = name_column.GetRight() - 4.0F * s;
        std::wstring uptime;
        if (job.started_unix_ms && now_unix_ms >= *job.started_unix_ms) {
            uptime = details::FormatUptime(now_unix_ms - *job.started_unix_ms);
        }
        const float uptime_width = TextWidth(graphics, uptime, line_font);
        const Gdiplus::TextRenderingHint hint = graphics.GetTextRenderingHint();
        graphics.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAlias);
        const float title_room = std::max(
            0.0F, text_right - text_left - (uptime.empty() ? 0.0F : uptime_width + 6.0F * s));
        DrawPlain(graphics, job.title, {text_left, line.Y, title_room, line.Height}, line_font,
                  white);
        if (!uptime.empty()) {
            DrawPlain(graphics, uptime,
                      {text_right - uptime_width, line.Y, uptime_width + 1.0F * s, line.Height},
                      line_font, muted);
        }
        graphics.SetTextRenderingHint(hint);

        // The figures, in the table's columns. A dash: the job's processes
        // cannot be told, or the column cannot be measured here. An ellipsis:
        // not summed yet.
        for (std::size_t c = 0; c < topapp::kColumnCount; ++c) {
            const auto column = static_cast<topapp::Column>(c);
            const auto& value = job.values[c];
            std::wstring text;
            if (value) {
                text = details::FormatValue(column, *value);
            } else if (table != nullptr && (table->available & topapp::Bit(column)) == 0) {
                text = L"—";
            } else if (!job.summed || table == nullptr ||
                       (table->measured & topapp::Bit(column)) == 0) {
                text = L"…";
            } else {
                text = L"—";
            }
            Gdiplus::RectF ink = px(geometry.columns[c]);
            ink.Y = line.Y;
            ink.Height = line.Height;
            ink.Width -= 4.0F * s;
            DrawText(graphics, text, ink, line_font, value ? white : muted,
                     Gdiplus::StringAlignmentFar);
        }
    }
    return hovered;
}
#endif

// A record asks for attention the way a compact cell does -- its own accent
// raised behind the bar and its outline made solid, breathing -- never by
// changing hue: with no labels, colour is what tells the bars apart. FPS only
// shows its stability; it is never raised.
void OsdOverlay::DrawTinyCell(Gdiplus::Graphics& graphics, const Layout& layout,
                              const std::uint64_t now_ms, const telemetry::Sample* reading,
                              const bool stale, const std::uint64_t start,
                              const std::uint64_t end) const {
    const float s = layout.scale;
    BOOL animations = FALSE;
    SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &animations, 0);
    const bool animate = animations != FALSE;
    const Gdiplus::Color amber(255, 255, 184, 72);
    const Gdiplus::Color red(255, 255, 82, 92);

    // The cell takes the header's status colour while protection needs the
    // reader: amber for a temperature warning or safe power, red for a fault.
    const Gdiplus::RectF cell{
        static_cast<float>(compact::kCellsMarginDip) * s, compact::kCellsTopDip * s,
        static_cast<float>(compact::kCellWidthDip) * s, tiny::kCellHeightDip * s};
    std::optional<Gdiplus::Color> protection;
    if (visual_ == OsdVisual::Fault) {
        protection = red;
    } else if (visual_ == OsdVisual::Protected || visual_ == OsdVisual::Warning) {
        protection = amber;
    }
    Gdiplus::GraphicsPath cell_path;
    AddRoundedRectangle(cell_path, cell, 3.0F * s);
    if (protection) {
        const BYTE pulse = compact::PulseAlpha(true, animate, now_ms);
        Gdiplus::SolidBrush fill(Gdiplus::Color(static_cast<BYTE>(pulse * 40 / 255),
                                                protection->GetR(), protection->GetG(),
                                                protection->GetB()));
        graphics.FillPath(&fill, &cell_path);
        Gdiplus::Pen outline(
            Gdiplus::Color(pulse, protection->GetR(), protection->GetG(), protection->GetB()),
            1.5F * s);
        graphics.DrawPath(&outline, &cell_path);
    } else {
        Gdiplus::SolidBrush fill(
            Gdiplus::Color(compact::BackgroundAlpha(15, background_opacity_), 203, 215, 231));
        graphics.FillPath(&fill, &cell_path);
        Gdiplus::Pen outline(Gdiplus::Color(42, 203, 215, 231), s);
        graphics.DrawPath(&outline, &cell_path);
    }

    struct Bar {
        Gdiplus::Color accent;
        // Nothing when there is no reading: the track stays empty, never zero.
        std::optional<double> level;
        std::optional<double> tick;
        bool raised{};
        bool dim{};
    };

    // The rule is DescribeBar's, the one the state sent to paired hosts is
    // built by, so this machine's Tiny and its bars on a host never differ.
    tiny::BarInputs in;
    if (reading != nullptr) {
        in.temperature_c = reading->temperature_c;
        in.power_w = reading->power_w;
        in.vram_percent = reading->vram_utilization_percent;
        in.gpu_percent = reading->gpu_utilization_percent;
        in.cpu_percent = reading->cpu_utilization_percent;
    }
    // One coherent live reading, as the cell takes.
    in.ram_percent = sysmem::Query().physical_percent;
    in.host_memory_low = host_memory_low_;
    // Against the window's peak, as its curve is.
    const auto* latest = net_history_ == nullptr ? nullptr : net_history_->Latest();
    if (latest != nullptr && latest->received_bytes_per_second && latest->sent_bytes_per_second) {
        in.network_bytes_per_second =
            std::max<double>(*latest->received_bytes_per_second, *latest->sent_bytes_per_second);
        in.network_peak = net_history_->PeakWithin(start, end);
    }
    if (fps_history_ != nullptr && fps_snapshot_.status == fps::Status::Ready) {
        in.fps = tiny::MeasureFpsStability(fps_history_->Samples(), now_ms);
    }
    in.trigger_temperature_c = trigger_temperature_c_;
    in.safe_power_w = safe_power_w_;
    in.maximum_power_w = maximum_power_w_;
    in.warning = visual_ == OsdVisual::Warning;
    in.safe_power = visual_ == OsdVisual::Protected;
    in.top_app_alerts = top_app_alerts_;
    const auto describe = [&](const compact::Metric metric) {
        const tiny::BarState state = tiny::DescribeBar(metric, in);
        Bar bar;
        bar.accent = Accent(metric);
        bar.level = state.level;
        bar.tick = state.tick;
        bar.raised = state.raised;
        // Telemetry's readings go stale together; RAM, network and FPS are
        // read live.
        bar.dim = stale && metric != compact::Metric::Ram && metric != compact::Metric::Network &&
                  metric != compact::Metric::Fps;
        return bar;
    };

    Gdiplus::FontFamily family(L"Segoe UI");
    Gdiplus::Font letter_font(&family, tiny::kLetterEmDip * s, Gdiplus::FontStyleBold,
                              Gdiplus::UnitPixel);
    const auto placed = CurrentPlacement();
    for (int i = 0; i < placed.count; ++i) {
        const compact::Metric metric = placed.cells[static_cast<std::size_t>(i)];
        const Bar bar = describe(metric);
        const tiny::BarSlot slot = tiny::BarAt(i, placed.count);
        const Gdiplus::RectF track{slot.x * s, slot.y * s, slot.width * s, slot.height * s};
        if (metric == compact::Metric::Hosts) {
            DrawHostsTinyBar(graphics, track, hosts_, letter_font, animate, now_ms, s);
            continue;
        }
        const Gdiplus::Color& accent = bar.accent;
        // The whole height, faint, so the reader sees where the top is.
        const BYTE pulse = compact::PulseAlpha(bar.raised, animate, now_ms);
        Gdiplus::SolidBrush track_fill(
            Gdiplus::Color(bar.raised ? static_cast<BYTE>(70 * pulse / 255) : 22, accent.GetR(),
                           accent.GetG(), accent.GetB()));
        graphics.FillRectangle(&track_fill, track);
        if (bar.raised) {
            Gdiplus::Pen outline(Gdiplus::Color(pulse, accent.GetR(), accent.GetG(), accent.GetB()),
                                 s);
            graphics.DrawRectangle(&outline, track);
        }
        if (bar.level) {
            // A reading of zero still stands a little above the floor, so it
            // never looks like the empty track that means no reading.
            const float height = std::max(static_cast<float>(*bar.level) * track.Height, 1.5F * s);
            Gdiplus::SolidBrush fill(
                Gdiplus::Color(bar.dim ? 140 : 235, accent.GetR(), accent.GetG(), accent.GetB()));
            graphics.FillRectangle(&fill, track.X, track.GetBottom() - height, track.Width, height);
        }
        // Where the alert begins, or for FPS where steady is: a reading past
        // it shows as the line crossing the bar.
        if (bar.tick) {
            const float y = track.GetBottom() - static_cast<float>(*bar.tick) * track.Height;
            Gdiplus::Pen tick(Gdiplus::Color(150, 237, 243, 251), s);
            graphics.DrawLine(&tick, track.X, y, track.GetRight(), y);
        }
        // The record's initial under its bar, quiet, and lit in the record's
        // accent while the bar is raised, so which record needs attention
        // reads as a letter and not only as a colour to look up.
        const wchar_t letter[2]{tiny::Letter(metric), L'\0'};
        DrawText(graphics, letter,
                 // Wider than the bar: a box this narrow must never trim a
                 // letter into an ellipsis. Neighbouring boxes may overlap.
                 {track.X - 2.0F * s, track.GetBottom(), track.Width + 4.0F * s,
                  tiny::kLetterRowDip * s},
                 letter_font,
                 bar.raised ? Gdiplus::Color(255, accent.GetR(), accent.GetG(), accent.GetB())
                            : Gdiplus::Color(225, 214, 222, 234),
                 Gdiplus::StringAlignmentCenter);
    }
}

// The fold control, drawn only while the header shows its buttons: hidden while
// the header is idle, and never in the game's copy, which cannot be clicked.
void OsdOverlay::DrawFoldControl(Gdiplus::Graphics& graphics, const Layout& layout,
                                 const HeaderMode header) const {
    if (!ShowsFold() || header != HeaderMode::Controls) return;
    const float s = layout.scale;
    const float width = static_cast<float>(layout.width);
    const float centre_x = width / 2.0F;
    // A hairline: one device pixel, two from 200 %, laid on whole pixels so it
    // stays one crisp row rather than two blurred ones.
    const float rule_px = s >= 2.0F ? 2.0F : 1.0F;
    const float row = static_cast<float>(layout.height) - tiny::kFoldFromBottomDip * s;
    const float centre_y = rule_px == 1.0F ? std::floor(row) + 0.5F : std::round(row);
    Gdiplus::Pen rule(Gdiplus::Color(105, 203, 215, 231), rule_px);
    const float inset = tiny::kFoldRuleInsetDip * s;
    const float gap = tiny::kFoldRuleBreakDip * s;
    graphics.DrawLine(&rule, inset, centre_y, centre_x - gap, centre_y);
    graphics.DrawLine(&rule, centre_x + gap, centre_y, width - inset, centre_y);

    const float plate_width = tiny::kFoldPlateWidthDip * s;
    const float plate_height = tiny::kFoldPlateHeightDip * s;
    Gdiplus::GraphicsPath plate;
    AddRoundedRectangle(
        plate,
        {centre_x - plate_width / 2.0F, centre_y - plate_height / 2.0F, plate_width, plate_height},
        1.0F * s);
    Gdiplus::SolidBrush fill(Gdiplus::Color(30, 203, 215, 231));
    graphics.FillPath(&fill, &plate);
    Gdiplus::Pen chevron(Gdiplus::Color(235, 224, 235, 248), 1.0F * s);
    chevron.SetLineJoin(Gdiplus::LineJoinRound);
    chevron.SetStartCap(Gdiplus::LineCapRound);
    chevron.SetEndCap(Gdiplus::LineCapRound);
    // Up over the cells: fold. Down in Tiny: unfold.
    const float half_width = tiny::kFoldGlyphWidthDip / 2.0F * s;
    const float half_height = tiny::kFoldGlyphHeightDip / 2.0F * s;
    const float edge_y = tiny_ ? centre_y - half_height : centre_y + half_height;
    const float tip_y = tiny_ ? centre_y + half_height : centre_y - half_height;
    const Gdiplus::PointF arrow[]{
        {centre_x - half_width, edge_y}, {centre_x, tip_y}, {centre_x + half_width, edge_y}};
    graphics.DrawLines(&chevron, arrow, 3);
}

bool OsdOverlay::Render() noexcept {
    timing::SlowUiScope phase(L"osd.layered.render");
    if (m_hWnd == nullptr) return false;
    render_error_ = ERROR_GEN_FAILURE;
    try {
        const Layout layout = CurrentLayout();
        ScopedScreenDc screen;
        if (screen.value == nullptr) return false;
        ScopedMemoryDc memory(screen.value);
        if (memory.value == nullptr) return false;

        void* pixels = nullptr;
        ScopedBitmap bitmap;
        bitmap.value = CreateLayeredDib(screen.value, layout.width, layout.height, pixels);
        if (bitmap.value == nullptr || pixels == nullptr) return false;
        const HGDIOBJ previous = SelectObject(memory.value, bitmap.value);
        if (!previous || previous == HGDI_ERROR) return false;
        ScopedSelection selection{memory.value, previous};

        Gdiplus::Bitmap surface(layout.width, layout.height, layout.width * 4,
                                PixelFormat32bppPARGB, static_cast<BYTE*>(pixels));
        Gdiplus::Graphics graphics(&surface);
        if (surface.GetLastStatus() != Gdiplus::Ok ||
            graphics.GetLastStatus() != Gdiplus::Ok) return false;
        graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        graphics.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);
        graphics.Clear(Gdiplus::Color(0, 0, 0, 0));

        // One clock reading for the state machine and the drawing, so a
        // transition and the frame that shows it cannot disagree.
        const std::uint64_t now_ms = GetTickCount64();
        UpdateFreshness(now_ms);
        std::vector<AlertLabel> labels;
        DrawSurface(graphics, layout, now_ms,
                    header_idle_ ? HeaderMode::Clock : HeaderMode::Controls, &labels);
        // The names go on last. Plates and still names are part of the kept
        // pixels; a moving name's text is drawn from a strip laid out once, so
        // a marquee frame costs a few rows and the strips, not the dashboard.
        std::vector<MarqueeStrip> strips;
        for (const AlertLabel& label : labels) {
            const Gdiplus::RectF band{label.x, label.y, label.width, label.height};
            if (label.text.empty() || band.Width <= 0.0F || band.Height <= 0.0F) continue;
            AlertFace face(label.em_px);
            const AlertLayout alert =
                MeasureAlert(graphics, face, label.text, band, label.em_px, label.scale);
            DrawAlertPlate(graphics, alert, label.scale);
            if (!alert.overflow) {
                Gdiplus::SolidBrush ink{Gdiplus::Color(static_cast<Gdiplus::ARGB>(label.argb))};
                graphics.DrawString(label.text.c_str(), -1, &face.font,
                                    Gdiplus::PointF{alert.window.X, alert.top}, &face.format, &ink);
                continue;
            }
            MarqueeStrip strip{label,
                               alert.window.X,
                               alert.window.Y,
                               alert.window.Width,
                               alert.window.Height,
                               alert.text_width};
            // The same name in the same face keeps the strip it already has.
            for (MarqueeStrip& kept : marquee_strips_) {
                if (kept.label.text == label.text && kept.label.em_px == label.em_px &&
                    kept.label.argb == label.argb && kept.text_width == alert.text_width &&
                    kept.window_height == alert.window.Height && !kept.pixels.empty()) {
                    strip.pixels = std::move(kept.pixels);
                    strip.pixels_width = kept.pixels_width;
                    strip.pixels_height = kept.pixels_height;
                    break;
                }
            }
            if (strip.pixels.empty()) {
                strip.pixels = RenderAlertStrip(face, label.text, alert, label.argb,
                                                strip.pixels_width, strip.pixels_height);
            }
            strips.push_back(std::move(strip));
        }
        if (!strips.empty()) {
            graphics.Flush(Gdiplus::FlushIntentionSync);
            const auto* first = static_cast<const std::uint8_t*>(pixels);
            marquee_base_.assign(first, first + static_cast<std::size_t>(layout.width) *
                                                    static_cast<std::size_t>(layout.height) * 4);
            marquee_base_width_ = layout.width;
            marquee_base_height_ = layout.height;
            ++marquee_base_serial_;
            for (MarqueeStrip& strip : strips) {
                DrawMovingText(
                    graphics, strip.pixels, strip.pixels_width, strip.pixels_height,
                    {strip.window_x, strip.window_y, strip.window_width, strip.window_height},
                    strip.text_width, strip.label.scale,
                    now_ms > strip.label.since_ms ? now_ms - strip.label.since_ms : 0);
            }
        }
        const bool moving = !strips.empty();
        marquee_strips_ = std::move(strips);
        RECT window{};
        GetWindowRect(&window);
        POINT destination{window.left, window.top};
        POINT source{};
        SIZE size{layout.width, layout.height};
        BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
        graphics.Flush(Gdiplus::FlushIntentionSync);
        const BOOL updated = UpdateLayeredWindow(m_hWnd, screen.value, &destination, &size,
            memory.value, &source, 0, &blend, ULW_ALPHA);
        render_error_ = updated ? ERROR_SUCCESS : GetLastError();
        if (moving && !marquee_running_) {
            marquee_running_ = SetTimer(kMarqueeTimerId, kMarqueeIntervalMs) != 0;
        } else if (!moving) {
            StopMarquee();
        }
        return updated != FALSE;
    } catch (...) {
        return false;
    }
}

void OsdOverlay::RenderMarqueeFrame() noexcept {
    timing::SlowUiScope phase(L"osd.marquee.frame");
    if (!Visible() || marquee_strips_.empty() || marquee_base_.empty()) {
        StopMarquee();
        return;
    }
    // The dashboard is not repainted while a cell is carried or the window is
    // moved; the next full render takes the names up again.
    if (drag_from_ >= 0 || move_grab_) return;
    try {
        const Layout layout = CurrentLayout();
        const int width = marquee_base_width_;
        const int height = marquee_base_height_;
        // The window changed shape since the pixels were kept: wait for the
        // render that follows every change of shape.
        if (layout.width != width || layout.height != height) return;
        if (marquee_dc_ == nullptr || marquee_surface_width_ != width ||
            marquee_surface_height_ != height) {
            ReleaseMarqueeSurface();
            ScopedScreenDc screen;
            if (screen.value == nullptr) return;
            marquee_dc_ = CreateCompatibleDC(screen.value);
            if (marquee_dc_ == nullptr) return;
            marquee_bitmap_ = CreateLayeredDib(screen.value, width, height, marquee_pixels_);
            if (marquee_bitmap_ == nullptr || marquee_pixels_ == nullptr) {
                ReleaseMarqueeSurface();
                return;
            }
            marquee_previous_ = SelectObject(marquee_dc_, marquee_bitmap_);
            marquee_surface_width_ = width;
            marquee_surface_height_ = height;
            marquee_surface_serial_ = 0;
        }
        auto* surface_pixels = static_cast<std::uint8_t*>(marquee_pixels_);
        // A new render: the whole base, once. Every other frame restores only
        // the rows under the moving names.
        if (marquee_surface_serial_ != marquee_base_serial_) {
            std::memcpy(surface_pixels, marquee_base_.data(), marquee_base_.size());
            marquee_surface_serial_ = marquee_base_serial_;
        }
        const std::size_t stride = static_cast<std::size_t>(width) * 4;
        RECT dirty{width, height, 0, 0};
        for (const MarqueeStrip& strip : marquee_strips_) {
            const int left = std::clamp(static_cast<int>(std::floor(strip.window_x)), 0, width);
            const int right = std::clamp(
                static_cast<int>(std::ceil(strip.window_x + strip.window_width)), 0, width);
            const int top = std::clamp(static_cast<int>(std::floor(strip.window_y)), 0, height);
            const int bottom = std::clamp(
                static_cast<int>(std::ceil(strip.window_y + strip.window_height)), 0, height);
            for (int y = top; y < bottom; ++y) {
                const std::size_t offset =
                    static_cast<std::size_t>(y) * stride + static_cast<std::size_t>(left) * 4;
                std::memcpy(surface_pixels + offset, marquee_base_.data() + offset,
                            static_cast<std::size_t>(right - left) * 4);
            }
            dirty.left = std::min<LONG>(dirty.left, left);
            dirty.top = std::min<LONG>(dirty.top, top);
            dirty.right = std::max<LONG>(dirty.right, right);
            dirty.bottom = std::max<LONG>(dirty.bottom, bottom);
        }
        if (dirty.right <= dirty.left || dirty.bottom <= dirty.top) return;

        Gdiplus::Bitmap surface(width, height, static_cast<INT>(stride), PixelFormat32bppPARGB,
                                surface_pixels);
        Gdiplus::Graphics graphics(&surface);
        if (surface.GetLastStatus() != Gdiplus::Ok || graphics.GetLastStatus() != Gdiplus::Ok)
            return;
        const std::uint64_t now_ms = GetTickCount64();
        for (MarqueeStrip& strip : marquee_strips_) {
            DrawMovingText(
                graphics, strip.pixels, strip.pixels_width, strip.pixels_height,
                {strip.window_x, strip.window_y, strip.window_width, strip.window_height},
                strip.text_width, strip.label.scale,
                now_ms > strip.label.since_ms ? now_ms - strip.label.since_ms : 0);
        }
        graphics.Flush(Gdiplus::FlushIntentionSync);
        // Only the rows that changed, and no move: the window stays where the
        // last render put it.
        POINT source{};
        SIZE size{width, height};
        BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
        UPDATELAYEREDWINDOWINFO info{};
        info.cbSize = sizeof(info);
        info.psize = &size;
        info.hdcSrc = marquee_dc_;
        info.pptSrc = &source;
        info.pblend = &blend;
        info.dwFlags = ULW_ALPHA;
        info.prcDirty = &dirty;
        (void)UpdateLayeredWindowIndirect(m_hWnd, &info);
    } catch (...) {
    }
}

void OsdOverlay::ReleaseMarqueeSurface() noexcept {
    if (marquee_dc_ != nullptr) {
        if (marquee_previous_ != nullptr && marquee_previous_ != HGDI_ERROR) {
            SelectObject(marquee_dc_, marquee_previous_);
        }
        DeleteDC(marquee_dc_);
    }
    if (marquee_bitmap_ != nullptr) DeleteObject(marquee_bitmap_);
    marquee_dc_ = nullptr;
    marquee_bitmap_ = nullptr;
    marquee_previous_ = nullptr;
    marquee_pixels_ = nullptr;
    marquee_surface_width_ = 0;
    marquee_surface_height_ = 0;
    marquee_surface_serial_ = 0;
}

void OsdOverlay::StopMarquee() noexcept {
    if (marquee_running_ && m_hWnd != nullptr) KillTimer(kMarqueeTimerId);
    marquee_running_ = false;
    marquee_strips_.clear();
    marquee_base_.clear();
    marquee_base_width_ = 0;
    marquee_base_height_ = 0;
    ReleaseMarqueeSurface();
}

void OsdOverlay::SetTopApps(const topapp::Board& board) noexcept {
    if (top_apps_ == board) return;
    try {
        top_apps_ = board;
    } catch (...) {
        top_apps_ = {};
    }
    RequestRefresh();
}

}  // namespace gtg::tray
