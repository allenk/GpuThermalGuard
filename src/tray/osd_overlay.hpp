#pragma once

#include <cstdint>
#include <optional>
#include <utility>
#include <string>
#include <vector>
#include <string_view>

#include <atlbase.h>
#include <atlapp.h>
#include <atlwin.h>
#include <wtsapi32.h>

#include "telemetry/telemetry_history.hpp"
#include "telemetry/telemetry_freshness.hpp"
#include "tray/osd_compact.hpp"
#include "tray/osd_placement.hpp"
#include "fps/fps_rate.hpp"
#include "fps/fps_history.hpp"
#include <atomic>
#include <thread>

// Forward-declared rather than including <gdiplus.h> here. This header is
// pulled in by the tray, the tests and the smoke harnesses; GDI+ is an
// implementation detail of how the dashboard is drawn, and only the drawing
// entry points below mention it.
namespace Gdiplus {
class Color;
class Graphics;
class RectF;
}  // namespace Gdiplus

#include "endtask/job.hpp"
#include "sysmem/host_memory.hpp"
#include "net/action.hpp"
#include "net/history.hpp"
#include "sysmem/reclaim.hpp"
#include "topapp/board.hpp"
#include "topapp/details.hpp"
#include "tray/osd_animation.hpp"
#include "tray/osd_details.hpp"
#include "tray/osd_hosts.hpp"

namespace gtg::tray {

class OsdOverlay;

class OsdDragHandle final : public ATL::CWindowImpl<OsdDragHandle, ATL::CWindow> {
public:
    DECLARE_WND_CLASS_EX(L"GpuThermalGuard.OsdDragHandle.v1", 0, 0)

    BEGIN_MSG_MAP(OsdDragHandle)
        MESSAGE_HANDLER(WM_LBUTTONDOWN, OnTogglePointer)
        MESSAGE_HANDLER(WM_LBUTTONUP, OnTogglePointer)
        MESSAGE_HANDLER(WM_CAPTURECHANGED, OnTogglePointer)
        MESSAGE_HANDLER(WM_CANCELMODE, OnTogglePointer)
        MESSAGE_HANDLER(WM_NCHITTEST, OnNcHitTest)
        MESSAGE_HANDLER(WM_MOUSEACTIVATE, OnMouseActivate)
        MESSAGE_HANDLER(WM_WINDOWPOSCHANGED, OnWindowPosChanged)
        MESSAGE_HANDLER(WM_ENTERSIZEMOVE, OnEnterSizeMove)
        MESSAGE_HANDLER(WM_MOVING, OnMoving)
        MESSAGE_HANDLER(WM_EXITSIZEMOVE, OnExitSizeMove)
        MESSAGE_HANDLER(WM_ERASEBKGND, OnEraseBackground)
    END_MSG_MAP()

    void SetOwner(OsdOverlay* owner) noexcept { owner_ = owner; }

private:
    LRESULT OnNcHitTest(UINT, WPARAM, LPARAM, BOOL&);
    LRESULT OnMouseActivate(UINT, WPARAM, LPARAM, BOOL&);
    LRESULT OnWindowPosChanged(UINT, WPARAM, LPARAM, BOOL&);
    LRESULT OnEnterSizeMove(UINT, WPARAM, LPARAM, BOOL&);
    LRESULT OnMoving(UINT, WPARAM, LPARAM, BOOL&);
    LRESULT OnExitSizeMove(UINT, WPARAM, LPARAM, BOOL&);
    LRESULT OnEraseBackground(UINT, WPARAM, LPARAM, BOOL&);

    OsdOverlay* owner_{nullptr};
    LRESULT OnTogglePointer(UINT, WPARAM, LPARAM, BOOL&);
};

// A drag image is a layered popup owned by the overlay, showing the carried
// cell. Its content is set once at press, so moving it is a SetWindowPos and
// never a repaint -- which is why the 500 ms presentation cadence survives
// dragging untouched.
class OsdDragImage final : public ATL::CWindowImpl<OsdDragImage, ATL::CWindow> {
public:
    DECLARE_WND_CLASS_EX(L"GpuThermalGuard.OsdDragImage.v1", 0, 0)
    BEGIN_MSG_MAP(OsdDragImage)
        MESSAGE_HANDLER(WM_NCHITTEST, OnNcHitTest)
    END_MSG_MAP()
private:
    LRESULT OnNcHitTest(UINT, WPARAM, LPARAM, BOOL&) { return HTTRANSPARENT; }
};

// The busy indicator for a cell whose record is doing work.
//
// A second owned, topmost, layered popup, created over one cell and destroyed
// when the work is done and the minimum visible interval has elapsed. It earns
// its existence three times over:
//
//  - It animates on its own timer, so the overlay's 500 ms presentation
//    cadence is untouched. That cadence is why PulseAlpha had to be a
//    four-second breath; this sidesteps it entirely.
//  - It sits above the cell, so further clicks land on it. Blocking input
//    costs no branch in hit testing.
//  - Its existence *is* the in-flight guard. A separate boolean could
//    disagree with what the reader can see; a window cannot.
//
// It is deliberately NOT OsdDragImage. That one is WS_EX_TRANSPARENT and
// returns HTTRANSPARENT so the mouse passes straight through, which is the
// exact opposite contract. Flipping one window's input behaviour on a flag is
// how a control that can never be clicked gets shipped, and this project has
// already done that once.
class OsdBusyIndicator final
    : public ATL::CWindowImpl<OsdBusyIndicator, ATL::CWindow> {
public:
    DECLARE_WND_CLASS_EX(L"GpuThermalGuard.OsdBusyIndicator.v1", 0, 0)
    BEGIN_MSG_MAP(OsdBusyIndicator)
        MESSAGE_HANDLER(WM_NCHITTEST, OnNcHitTest)
        MESSAGE_HANDLER(WM_TIMER, OnTimer)
    END_MSG_MAP()

    // `accent` is ARGB so this header need not reach for GDI+.
    // The indicator's pixels, into a caller-provided surface at a caller-
    // provided size. Does not clear and does not consult a window: see the
    // definition.
    void DrawInto(Gdiplus::Graphics& graphics, int width, int height) const;
    bool Begin(HWND owner, const RECT& screen_rect, std::uint32_t accent,
               float scale, std::wstring label,
               animation::Effect effect = animation::kDefaultEffect) noexcept;
    // Swap the sweep for a figure. The window stays where it is and the cell
    // goes back to being a cell when it comes down -- nothing pops up, nothing
    // takes focus, nothing interrupts a game.
    // `bars` draws a three-bar signal mark to the left of the figure, `n` of
    // three filled. Negative draws no mark, which is what a reclaim wants: a
    // number of gigabytes is not a strength of anything.
    void ShowResult(std::wstring text, std::uint32_t tint,
                    int bars = -1) noexcept;
    void End() noexcept;
    [[nodiscard]] bool Active() const noexcept { return m_hWnd != nullptr; }

private:
    // Swallow the pointer rather than pass it through: that is the whole
    // point of being here.
    LRESULT OnNcHitTest(UINT, WPARAM, LPARAM, BOOL&) { return HTCLIENT; }
    LRESULT OnTimer(UINT, WPARAM, LPARAM, BOOL&);
    void Paint() noexcept;

    static constexpr UINT_PTR kAnimationTimerId = 1;
    static constexpr UINT kAnimationIntervalMs = 33;   // its own cadence

    std::uint32_t accent_{};
    animation::Effect effect_{animation::kDefaultEffect};
    float scale_{1.0F};
    std::wstring label_;
    std::wstring result_;
    std::uint32_t result_tint_{};
    int result_bars_{-1};
    bool showing_result_{};
    std::uint64_t started_ms_{};
};

// Which action the busy indicator is currently standing for.
//
// One enum rather than one boolean per action: two booleans can both be true,
// and the whole point of routing every action through a single indicator is
// that only one can be running.
enum class CellAction {
    None,
    Reclaim,   // RAM: trim working sets, report what was freed
    Network,   // NET: measure the foreground program's path, report a verdict
    End,       // Details: end the selected process, report what became of it
};

enum class OsdVisual {
    Neutral,
    Armed,
    Warning,
    Protected,
    Fault,
};

class OsdOverlay final : public ATL::CWindowImpl<OsdOverlay, ATL::CWindow> {
public:
    // A joinable std::thread member would call std::terminate if the overlay
    // were destroyed while an action was still running. Every worker is
    // bounded, so joining here is finite.
    ~OsdOverlay() {
        EndAction();
        ReleaseMarqueeSurface();
    }

    // CS_DBLCLKS is required: without it Windows delivers no WM_LBUTTONDBLCLK
    // to this class at all, and a cell activation would simply never arrive.
    DECLARE_WND_CLASS_EX(L"GpuThermalGuard.OsdOverlay.v1",
                         CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS, 0)

    BEGIN_MSG_MAP(OsdOverlay)
        MESSAGE_HANDLER(WM_LBUTTONDOWN, OnTogglePointer)
        MESSAGE_HANDLER(WM_LBUTTONUP, OnTogglePointer)
        MESSAGE_HANDLER(WM_LBUTTONDBLCLK, OnCellActivate)
        MESSAGE_HANDLER(WM_CAPTURECHANGED, OnTogglePointer)
        MESSAGE_HANDLER(WM_CANCELMODE, OnTogglePointer)
        MESSAGE_HANDLER(WM_NCHITTEST, OnNcHitTest)
        MESSAGE_HANDLER(WM_MOUSEACTIVATE, OnMouseActivate)
        MESSAGE_HANDLER(WM_DPICHANGED, OnDpiChanged)
        MESSAGE_HANDLER(WM_DISPLAYCHANGE, OnDisplayChanged)
        MESSAGE_HANDLER(WM_SETTINGCHANGE, OnDisplayChanged)
        MESSAGE_HANDLER(WM_WTSSESSION_CHANGE, OnSessionChanged)
        MESSAGE_HANDLER(WM_POWERBROADCAST, OnPowerBroadcast)
        MESSAGE_HANDLER(WM_ENTERSIZEMOVE, OnEnterSizeMove)
        MESSAGE_HANDLER(WM_MOVING, OnMoving)
        MESSAGE_HANDLER(WM_EXITSIZEMOVE, OnExitSizeMove)
        MESSAGE_HANDLER(WM_ERASEBKGND, OnEraseBackground)
        MESSAGE_HANDLER(WM_TIMER, OnOverlayTimer)
        MESSAGE_HANDLER(WM_TIMER, OnRefreshTimer)
        MESSAGE_HANDLER(WM_MOUSEMOVE, OnDragMove)
        MESSAGE_HANDLER(WM_SETCURSOR, OnDragCursor)
    END_MSG_MAP()

    [[nodiscard]] bool Collapsed() const noexcept { return collapsed_; }

    // The shape to restore at the next start: the compact one while Details
    // or the Host View has only borrowed the expanded shape from a compact cell.
    [[nodiscard]] bool CollapsedAtRest() const noexcept {
        return collapsed_ || details_from_compact_ || host_view_from_compact_;
    }
    // Set before Initialize, so the window is created at the size the reader
    // last left it rather than being resized in front of them. Persistence
    // itself stays with the caller, beside the position it already saves --
    // the overlay draws, it does not own the registry.
    void RestoreCollapsed(const bool collapsed) noexcept { collapsed_ = collapsed; }

    // Tiny: the compact dashboard folded into its header and one cell of bars.
    // A form of the compact shape, not a third shape: the chevron still opens
    // the expanded view, and collapsing returns to whichever form was showing.
    // Restored before Initialize for the same reason the shape is.
    [[nodiscard]] bool Tiny() const noexcept { return tiny_; }

    void RestoreTiny(const bool tiny) noexcept { tiny_ = tiny; }

    // Cards: the expanded view drawn as large cells, two across, each carrying
    // what its lane carries. The reader's choice, off unless made. Lanes and
    // cards share one window, so switching never moves or resizes the OSD;
    // collapsing keeps the choice for the next expand, as Tiny's is kept.
    [[nodiscard]] bool CardView() const noexcept { return cards_; }

    void RestoreCardView(const bool cards) noexcept { cards_ = cards; }

    void SetCardView(bool cards) noexcept;
    // Each shape's own remembered position, set before Initialize like the
    // shape itself. Initialize still takes the position to open at; the caller
    // passes the one for the restored shape.
    void RestorePositions(const placement::ModePositions& positions) noexcept {
        positions_ = positions;
    }
    // Both positions as they stand now: the current shape's is where the
    // window is, the other's is what it remembers. What the caller persists.
    [[nodiscard]] placement::ModePositions Positions() const noexcept;
    [[nodiscard]] bool Initialize(HWND notification_window,
                                  const telemetry::History* history,
                                  bool has_saved_position,
                                  POINT saved_position,
                                  bool& placement_repaired);
    void Shutdown() noexcept;
    void SetVisible(bool visible);
    [[nodiscard]] bool Visible() const noexcept;
    // The in-game overlay is standing in for this window.
    // A temporary hide, separate from the
    // user's switch: SetVisible while suppressed only records what to restore,
    // nothing is persisted, and the topmost watchdog leaves a hidden window
    // alone.
    void SetSuppressed(bool suppressed);
    // The user's switch: Visible() unless suppressed, then what to restore.
    [[nodiscard]] bool Wanted() const noexcept;
    // The overlay's O beside the status dot:
    // a button that does what the hotkey does, coloured by what it would do
    // for the program in front. None while the overlay is off.
    // Installing: the program in front is being attached; the O turns.
    enum class OverlayMark { None, Attachable, Installing, Live };
    void SetOverlayMark(OverlayMark mark) noexcept;
    // The program in front cannot take an overlay: the O turns red briefly.
    // Clicking the O and pressing the hotkey both end up here.
    void FlashOverlayRefusal() noexcept;
    // Posted to this window when the O is clicked; the overlay runtime, which
    // subclasses it, presses exactly as the hotkey does.
    static constexpr UINT kOverlayPressMessage = WM_APP + 60;
    void RequestRefresh() noexcept;
    void SetThresholds(int trigger_temperature_c, int safe_power_w,
                       std::optional<double> maximum_power_w) noexcept;
    void SetCurrentPowerLimit(std::optional<double> current_power_limit_w) noexcept;
    void SetStatus(std::wstring_view status, OsdVisual visual);
    void SetFpsEnabled(bool enabled) noexcept;
    void SetFpsSnapshot(fps::Snapshot snapshot) noexcept;
    void SetFpsHistory(const fps::History* history) noexcept {
        fps_history_ = history;
        RequestRefresh();
    }
    // The GPU telemetry the lanes and curves are drawn from.
    //
    // Exists so the history can be attached without a window, which is what the
    // other three already allow and this one did not: it was reachable only
    // through Initialize(), and Initialize() is what creates the window. So a
    // caller that wants pixels and not a window -- an in-game overlay obtaining
    // the same dashboard the desktop draws, via RenderToBitmap -- could produce
    // the chrome and none of the readings.
    //
    // An earlier change separated the drawing from the window; this separates
    // the data from it,
    // which was the other half of the same seam.
    //
    // Initialize() calls this rather than assigning directly, so there is one
    // path in and its callers are unchanged.
    void SetTelemetryHistory(const telemetry::History* history) noexcept {
        history_ = history;
        RequestRefresh();
    }
    // The reader's arrangement governs both the compact cells and the
    // expanded lanes; only the compact view can edit it.
    void SetCompactLayout(compact::Layout layout) noexcept;
    void SetCompactLocked(bool locked) noexcept;
    // The reader's chosen size, in hundredths, or 0 to follow the display.
    // Resolved by settings::EffectiveOsdScale, which is where the rule lives;
    // this only carries the stored number in.
    void SetScalePercent(int scale_percent) noexcept;
    [[nodiscard]] int ScalePercent() const noexcept { return scale_percent_; }

    // A rendered dashboard with no window behind it. 32-bit BGRA, top-down,
    // stride = width * 4.
    struct Bitmap {
        int width{};
        int height{};
        float scale{};
        std::vector<std::uint8_t> pixels;
    };

    // UpdateLayeredWindow requires premultiplied alpha; a GPU overlay's
    // default blend state expects straight. Whoever consumes the pixels says
    // which it wants rather than converting them afterwards and guessing.
    enum class AlphaMode { Premultiplied, Straight };

    // Declare a tick: it is now `now_ms`, re-evaluate whatever is derived from
    // the clock.
    //
    // Exists because the derivation was reachable only from Render(), which is
    // the window path, and RequestRefresh() is gated on Visible(). A caller
    // without a window therefore stayed at FreshnessState::NoData for its whole
    // life and drew every reading as stale however fresh it was.
    //
    // Named for what the caller is declaring rather than for what is currently
    // derived from it. Freshness is the only thing today; a public name pinned
    // to one internal state machine would be wrong the moment there are two.
    //
    // Pairs with RenderToBitmap, in this order, which is the order Render()
    // already uses:
    //
    //     overlay.AdvanceTo(now);
    //     overlay.RenderToBitmap(scale, w, h, now, AlphaMode::Straight, out);
    void AdvanceTo(std::uint64_t now_ms) noexcept { UpdateFreshness(now_ms); }

    // The dashboard as it is now, at a scale and in a space the caller
    // chooses, with the busy indicator composited INTO it rather than left in
    // a second window. That composite is the reason this exists: a capture of
    // the OSD's window cannot contain the indicator, because the indicator is
    // not in that window.
    //
    // Requires no window of its own. `now_ms` comes from the caller so that
    // every output drawn from one tick agrees; this only reads state and
    // never advances it -- UpdateFreshness does that, once per tick.
    [[nodiscard]] bool RenderToBitmap(float scale, int available_width_dip,
                                      int available_height_dip,
                                      std::uint64_t now_ms, AlphaMode alpha,
                                      Bitmap& out) const noexcept;

    // The display the OVERLAY is on, which is not necessarily the one the
    // main dialog is on. The size setting governs this window, so this is the
    // DPI its "follow the display" entry has to report.
    //
    // Zero when there is no window yet, and zero means UNKNOWN rather than
    // 96. The dialog is built before the overlay exists, so a 96 fallback
    // here printed "Auto (100%)" on a 175 % machine -- a confidently wrong
    // number, which is worse than no number.
    [[nodiscard]] unsigned CurrentDpi() const noexcept;
    [[nodiscard]] compact::Layout compact_layout() const noexcept { return layout_; }
    [[nodiscard]] bool compact_locked() const noexcept { return compact_locked_; }
    void SetRamEnabled(bool enabled) noexcept;
    // Windows' own low-memory signal, sampled by the Tray on its existing
    // tick. The overlay only renders it; it never decides what "low" means.
    // The policy is settable so the tray's brute-force entry can pass its own
    // later, and so a test can exercise the indicator without modifying the
    // machine it runs on.
    void SetReclaimPolicy(const sysmem::reclaim::Policy& policy) noexcept {
        reclaim_policy_ = policy;
    }
    void SetHostMemoryLow(bool low) noexcept {
        if (host_memory_low_ == low) return;
        host_memory_low_ = low;
        RequestRefresh();
    }
    void SetNetHistory(const net::History* history) noexcept {
        net_history_ = history;
        RenderLatest();
    }
    void SetNetEnabled(bool enabled) noexcept;
    // A test seam, with the same justification as SetReclaimPolicy above:
    // without it the only way to exercise the network gesture is to enable
    // extended statistics on some other program's connections on whatever
    // machine the test is running on. The probe itself is verified against a
    // real process, by hand, elevated -- not here.
    void StubNetworkProbe(net::Verdict verdict, net::ProbeStatus status) noexcept {
        net_stub_ = std::pair{verdict, status};
    }
    // Which records are placed, in one place.
    //
    // This expression used to be written out at each of eight call sites, so
    // adding the eighth record meant finding all eight -- and the first
    // attempt found one, which sized the window for seven records while the
    // painter drew eight and put the last cell outside the window.
    [[nodiscard]] compact::Placement CurrentPlacement() const noexcept {
        return compact::Resolve(layout_, ram_enabled_, fps_enabled_, net_enabled_, hosts_enabled_,
                                unsourced_);
    }
    // The records this machine has no source for. They are not placed, and the
    // stored arrangement is left as it is.
    void SetUnsourcedRecords(compact::RecordMask unsourced) noexcept;
    // How opaque the background is, in percent (a step of
    // settings::kOsdBackgroundOpacitySteps). Drawn at once, desktop and game.
    void SetBackgroundOpacity(int percent) noexcept;
    [[nodiscard]] int BackgroundOpacity() const noexcept { return background_opacity_; }
    void SetRamHistory(const sysmem::History* history) noexcept {
        ram_history_ = history;
        RequestRefresh();
    }

    // The app behind each record in alert, floated over that record's curve.
    // An empty board draws nothing.
    void SetTopApps(const topapp::Board& board) noexcept;
    // The records in alert under the top-app rule, as topapp::Bit flags,
    // whether or not names are being looked for. Tiny raises their bars at the
    // moments the cells would float a name, so the two forms never disagree.
    void SetTopAppAlerts(std::uint32_t mask) noexcept;

    // Details: the top apps of one column, in the expanded view's own window.
    // A double-click opens it where a record has no action of its own, as does
    // the expanded header's list button; its back control, the list button,
    // collapsing, hiding, or the in-game overlay taking over closes it. Its App
    // heading switches the name column between name, location and process id;
    // a hovered row's process is named in the footer, and a double-click shows
    // that process's working directory in Explorer. While open, the column it
    // is sorted by; the Tray keeps the sampler's Details on exactly while this
    // has a value.
    [[nodiscard]] std::optional<topapp::Column> DetailsRecord() const noexcept {
        return details_record_;
    }

    // While the Host View is open, the paired host whose page it shows.
    [[nodiscard]] std::optional<std::uint64_t> HostViewPeer() const noexcept {
        return host_view_peer_;
    }

    // Details' selected process, while there is one: a click on a row selects
    // the process it names for the sorted column, and the title's control
    // then ends it -- armed by a first press, started by a second within
    // endtask::kConfirmMs. The job runs on its own thread (endtask::Job) and
    // outlives the indicator: leaving Details takes the indicator down and
    // leaves the job to finish and be logged.
    [[nodiscard]] std::optional<std::uint32_t> DetailsSelectedPid() const noexcept {
        if (!details_selected_) return std::nullopt;
        return details_selected_->pid;
    }

    // The sampler's latest table, handed over on the UI tick. Ignored while
    // Details is closed.
    void SetTopAppDetails(const topapp::Details& details) noexcept;
    // Paired GTGs: the record is placed while Hosts is on and a host is
    // paired, and draws the view it is given, which says which four hosts and
    // how each reads. The view is built on the UI thread from the link's table.
    void SetHostsEnabled(bool enabled) noexcept;
    void SetHosts(osd_hosts::View view) noexcept;
#ifdef GTG_FEATURE_CKP
    // cmdkeeper's live jobs, for the block under Details' rows, built on the
    // UI thread from the watcher's last reading. Drawn only while Details is.
    void SetWork(details::WorkView view) noexcept;
#endif
    [[nodiscard]] POINT Position() const noexcept;

private:
    friend class OsdDragHandle;
    LRESULT OnTogglePointer(UINT, WPARAM, LPARAM, BOOL&);
    LRESULT HandleTogglePointer(UINT message, HWND input_window, LPARAM point) noexcept;
    LRESULT OnCellActivate(UINT, WPARAM, LPARAM point, BOOL& handled);
    LRESULT OnOverlayTimer(UINT, WPARAM id, LPARAM, BOOL& handled);
    [[nodiscard]] bool ReportActionResult(std::uint64_t now) noexcept;
    // Everything an action needs before its worker starts: the indicator over
    // the right cell, in that record's accent, with the timing reset. Written
    // once because the two actions differ only in what the worker does and
    // what the result says -- not in any of this. A slot below zero is Details'
    // action control: the indicator stands over it instead of a cell. Its
    // label is the record's, or `label` when one is given: the app being
    // ended.
    [[nodiscard]] bool BeginAction(int slot, compact::Metric metric,
                                   std::wstring label = {}) noexcept;
    // An action running for Details rather than a cell, which leaving Details
    // ends. The turning O is neither: it is no action at all.
    [[nodiscard]] bool DetailsActionRunning() const noexcept {
        return busy_indicator_.Active() && active_action_ != CellAction::None && action_slot_ < 0;
    }
    void BeginReclaim(int slot) noexcept;
    void BeginNetworkProbe(int slot) noexcept;
    // Ends the selected process, with the indicator over Details' control.
    void BeginEnd(endtask::Mode mode) noexcept;
    void ApplyEndReport(const endtask::Report& report) noexcept;
    void EndAction() noexcept;
    [[nodiscard]] bool ToggleHit(POINT point) const noexcept;
    [[nodiscard]] bool LockHit(POINT point) const noexcept;
    [[nodiscard]] bool FoldHit(POINT point) const noexcept;
    void ToggleCollapsed() noexcept;
    // The chevron's change of shape, keeping the chevron where it is, without
    // drawing: ToggleCollapsed, and Details opened from a cell, both use it.
    void SwitchShape() noexcept;
    void ToggleTiny() noexcept;
    void OpenDetails(topapp::Column column) noexcept;
    // From a compact cell: the window takes the expanded shape for Details,
    // and leaving Details gives the compact one back.
    void OpenDetailsFromCompact(topapp::Column column) noexcept;
    // Returns to the view Details was opened from -- the compact dashboard if
    // a cell opened it -- drawing it unless the window is about to be hidden.
    void LeaveDetails(bool draw) noexcept;
    // Drops Details' state and leaves the shape alone, for ToggleCollapsed.
    void ForgetDetails() noexcept;
    // Drops the selection, its armed control and its Force offer.
    void ClearDetailsSelection() noexcept;
    // Drops a selection no listed row names any more: its process left the
    // table, or the table moved on without it.
    void ReconcileDetailsSelection() noexcept;
    // The title control as it stands: the selection's or the column's.
    [[nodiscard]] details::Action DetailsControl() const noexcept;
    // A press on the title control: a column's action runs; End and Force
    // arm on the first press and start on the second.
    void PressDetailsControl() noexcept;
    // The listed row at a client point, or -1, and that row of the table.
    [[nodiscard]] int DetailsRowAt(POINT point) const noexcept;
    [[nodiscard]] const topapp::DetailsRow* ListedDetailsRow(int index) const noexcept;
#ifdef GTG_FEATURE_CKP
    // The listed line of the CKP block at `point`, or -1.
    [[nodiscard]] int DetailsWorkLineAt(POINT point) const noexcept;
#endif

    // The Host View: one paired host's page, opened by a double-click on the
    // Hosts record, on the host pressed or, off every host, on the first in
    // alert. It lives in the expanded view as Details does, and the two never
    // show together.
    void OpenHostView(std::uint64_t peer) noexcept;
    void OpenHostViewFromCompact(std::uint64_t peer) noexcept;
    // Back to where it was opened from, drawing unless about to be hidden.
    void LeaveHostView(bool draw) noexcept;
    // Drops its state and leaves the shape alone.
    void ForgetHostView() noexcept;
    // The host the Hosts record shows at a client point of the expanded view
    // or the compact cell, or the host the view opens on off every host.
    [[nodiscard]] std::optional<std::uint64_t> HostViewPeerAt(POINT point) const;
    [[nodiscard]] host_view::Hit HostViewHitAt(POINT point) const noexcept;

    [[nodiscard]] bool ShowsHostView() const noexcept {
#if GTG_OSD_CLICK_THROUGH
        return false;
#else
        return !collapsed_ && host_view_peer_.has_value();
#endif
    }

    // Pointer input reaches the body only outside click-through builds, and
    // Details lives in the expanded view.
    [[nodiscard]] bool ShowsDetails() const noexcept {
#if GTG_OSD_CLICK_THROUGH
        return false;
#else
        return !collapsed_ && details_record_.has_value();
#endif
    }

    // The Details button sits in the expanded header, where the compact
    // header has its lock; it is not offered without pointer input.
    [[nodiscard]] bool ShowsDetailsButton() const noexcept {
#if GTG_OSD_CLICK_THROUGH
        return false;
#else
        return !collapsed_;
#endif
    }

    [[nodiscard]] bool DetailsButtonHit(POINT point) const noexcept;
    [[nodiscard]] bool Arrangeable() const noexcept {
        return ShowsLock() && !compact_locked_;
    }
    void FinishArrangement(int from_slot, POINT point) noexcept;
    void BeginDragImage(compact::Metric metric, const compact::CellGrid& grid,
                        POINT cursor, POINT cell_origin) noexcept;
    void MoveDragImage(POINT cursor) noexcept;
    void EndDragImage() noexcept;
    // Arranging needs pointer input on the body, which click-through builds
    // deliberately do not have, so the control is not offered there.
    // Whether the O is offered as a button: in builds whose body takes the
    // pointer, while the overlay is on.
    [[nodiscard]] bool ShowsOverlayButton() const noexcept {
#if GTG_OSD_CLICK_THROUGH
        return false;
#else
        return overlay_mark_ != OverlayMark::None;
#endif
    }
    [[nodiscard]] bool OverlayHit(POINT point) const noexcept;
    [[nodiscard]] bool TitleShown() const noexcept;

    // Tiny has nothing to arrange, so it has no lock.
    [[nodiscard]] bool ShowsLock() const noexcept {
#if GTG_OSD_CLICK_THROUGH
        return false;
#else
        return collapsed_ && !tiny_;
#endif
    }

    // The fold control needs pointer input on the body, as the lock does.
    [[nodiscard]] bool ShowsFold() const noexcept {
#if GTG_OSD_CLICK_THROUGH
        return false;
#else
        return collapsed_;
#endif
    }
    bool collapsed_{};
    bool tiny_{};
    bool cards_{};
    // Open while set: the record Details is sorted by.
    std::optional<topapp::Column> details_record_;
    // The table to draw; empty until the first one arrives after opening.
    std::optional<topapp::Details> details_;
    // A press on Details' back, close or a column heading, and which.
    compact::Gesture details_gesture_;
    details::Hit details_pressed_{};
    // What the App column says, switched by its heading; the name at every
    // opening.
    details::NameView details_view_{details::NameView::Name};
    // The listed row under the pointer, whose process the footer names, or -1.
    int details_hover_{-1};
#ifdef GTG_FEATURE_CKP
    // cmdkeeper's live jobs (SetWork), and the line under the pointer or -1.
    details::WorkView work_;
    int work_hover_{-1};
#endif
    // Which columns the last table said this machine has, kept across
    // openings, and whether the column is still the one Details opened on:
    // only that one is turned from GPU to CPU (details::OpeningColumn).
    std::optional<std::uint32_t> details_available_;
    bool details_opening_column_{};
    // Set while Details is open because a compact cell asked for it: the
    // expanded shape is borrowed and goes back when Details closes.
    bool details_from_compact_{};
    compact::Gesture details_button_gesture_;
    // The selected process (DetailsSelectedPid), followed by identity.
    std::optional<details::Selection> details_selected_;
    // What a press on a row would select, taken when it was pressed: the
    // table can be replaced before the release.
    std::optional<details::Selection> details_press_selection_;
    // While End or Force is armed: the tick the arming lapses at.
    std::uint64_t details_armed_until_{};
    // The selection's app answered the polite request and stayed open, so
    // the control offers Force.
    bool details_force_offered_{};
    // Ending a process, on its own thread; it outlives the indicator and is
    // cancelled, never forced, when the overlay is destroyed.
    endtask::Job end_job_;
    // The process the running job is for, so its result is applied only to
    // the selection it was started from.
    std::optional<details::Selection> end_target_;
    compact::Gesture fold_gesture_;
    std::uint32_t top_app_alerts_{};
    // When the pointer was last over the window, and whether the header has
    // gone idle since.
    std::uint64_t last_pointer_ms_{};
    bool header_idle_{};
    placement::ModePositions positions_;
    // The point of the window the cursor grabbed, set for the length of a
    // system move loop. WM_MOVING's own rectangle cannot be snapped: it is the
    // previous rectangle plus the mouse's movement, so a snapped window could
    // never leave the edge.
    std::optional<POINT> move_grab_;
    compact::Gesture toggle_gesture_;
    compact::Gesture lock_gesture_;
    int drag_from_{-1};
    OsdDragImage drag_image_;
    // Host memory reclaim. The indicator's existence is the in-flight guard:
    // no separate boolean can disagree with what the reader can see.
    OsdBusyIndicator busy_indicator_;
    CellAction active_action_{CellAction::None};
    // Which cell the running action belongs to, so a composite can place the
    // indicator without a window to measure against. -1 when none.
    int action_slot_{-1};
    std::uint64_t action_started_ms_{};
    std::uint64_t action_visible_until_ms_{};
    std::uint64_t action_result_until_ms_{};
    std::atomic<bool> action_done_{false};
    std::thread action_worker_;
    sysmem::reclaim::Outcome reclaim_outcome_{};
    sysmem::reclaim::Policy reclaim_policy_{};
    // Written by the worker before it sets action_done_, read by the message
    // loop after it observes it. The release/acquire pair on that flag is what
    // publishes them; they are not atomic themselves and do not need to be.
    net::Verdict net_verdict_{};
    net::ProbeStatus net_status_{net::ProbeStatus::NoLibrary};
    std::optional<std::pair<net::Verdict, net::ProbeStatus>> net_stub_;
    compact::Metric drag_metric_{compact::Metric::Temperature};
    POINT drag_hotspot_{};
    struct Layout {
        int width{};
        int height{};
        int drag_height{};
        float scale{1.0F};
        int columns{1};
        int rows{1};
    };

    LRESULT OnNcHitTest(UINT, WPARAM, LPARAM, BOOL&);
    LRESULT OnMouseActivate(UINT, WPARAM, LPARAM, BOOL&);
    LRESULT OnDpiChanged(UINT, WPARAM, LPARAM, BOOL&);
    LRESULT OnDisplayChanged(UINT, WPARAM, LPARAM, BOOL&);
    LRESULT OnSessionChanged(UINT, WPARAM, LPARAM, BOOL&);
    LRESULT OnPowerBroadcast(UINT, WPARAM, LPARAM, BOOL&);
    LRESULT OnEnterSizeMove(UINT, WPARAM, LPARAM, BOOL&);
    LRESULT OnMoving(UINT, WPARAM, LPARAM, BOOL&);
    LRESULT OnExitSizeMove(UINT, WPARAM, LPARAM, BOOL&);
    LRESULT OnEraseBackground(UINT, WPARAM, LPARAM, BOOL&);
    LRESULT OnRefreshTimer(UINT, WPARAM, LPARAM, BOOL&);
    LRESULT OnDragMove(UINT, WPARAM, LPARAM, BOOL&);
    LRESULT OnDragCursor(UINT, WPARAM, LPARAM, BOOL&);

    // Whether anything is still reading the dashboard. One term today; an
    // in-game output adds a second here, and nowhere else.
    [[nodiscard]] bool WantsFrames() const noexcept { return Visible(); }
    void UpdateRefreshCadence() noexcept;
    [[nodiscard]] Layout CurrentLayout() const noexcept;
    // CurrentLayout without the window: the caller supplies the scale and the
    // space, so an output that is not a desktop window can ask for one too.
    [[nodiscard]] Layout MakeLayout(float scale, int available_width_dip,
                                    int available_height_dip) const noexcept;
    [[nodiscard]] bool FitToWorkArea(POINT& position, const Layout& layout) const noexcept;
    void ApplyPosition(POINT position, const Layout& layout) noexcept;
    void SynchronizeDragHandleToOverlay() noexcept;
    void HandleDragMove(int x, int y) noexcept;
    void HandleDragEnd() noexcept;
    // Magnetic alignment for a window-move in progress. `proposed` is the
    // moving window's rect; `body_height` is the dashboard's, which is taller
    // than the click-through drag strip that may be the one moving.
    void SnapMoving(RECT& proposed, int body_height) const noexcept;
    // Records where the cursor holds the moving window, for the whole drag.
    // Both windows share a top-left, so one grab serves either.
    void BeginMove(HWND moving) noexcept;
    void ScheduleTopmostRepair(std::wstring_view reason) noexcept;
    void RepairTopmost() noexcept;
    void RenderLatest() noexcept;
    void CheckZOrder() noexcept;
    // Advances the telemetry-freshness state machine, which logs its
    // transitions. Separate from the drawing so that producing a bitmap never
    // has a side effect -- see the definition.
    void UpdateFreshness(std::uint64_t now_ms) noexcept;
    // What the header's right end shows. The desktop window shows the
    // buttons while the pointer is near and the clock once it is idle; the
    // in-game bitmap cannot be clicked, so it always shows the clock.
    // GameClock is the in-game copy: the clock, and no OVL badge, since that
    // copy is the overlay.
    enum class HeaderMode { Controls, Clock, GameClock };

    // A name floated over a curve, in surface pixels. Plain numbers rather
    // than GDI+ types, like the busy indicator's accent.
    struct AlertLabel {
        float x{};
        float y{};
        float width{};
        float height{};
        float em_px{};
        float scale{};
        std::uint32_t argb{};
        std::wstring text;
        std::uint64_t since_ms{};
    };

    // The dashboard's pixels, with no output attached. See the definition
    // for why this is const. With `deferred`, the alert labels are listed
    // there instead of drawn, so the desktop can keep the pixels under them
    // and move a long name without redrawing the dashboard.
    void DrawSurface(Gdiplus::Graphics& graphics, const Layout& layout, std::uint64_t now_ms,
                     HeaderMode header, std::vector<AlertLabel>* deferred = nullptr) const;
    // Tiny's one cell, under DrawSurface's header. `reading` is the sample the
    // cells would show, or null; `stale` and the window come from the same
    // freshness evaluation the cells use.
    void DrawTinyCell(Gdiplus::Graphics& graphics, const Layout& layout, std::uint64_t now_ms,
                      const telemetry::Sample* reading, bool stale, std::uint64_t start,
                      std::uint64_t end) const;
    // The expanded view as cards, under DrawSurface's header. The arguments
    // are DrawTinyCell's, plus DrawSurface's `deferred` for the names floated
    // over the curves.
    void DrawCards(Gdiplus::Graphics& graphics, const Layout& layout, std::uint64_t now_ms,
                   const telemetry::Sample* reading, bool stale, std::uint64_t start,
                   std::uint64_t end, std::vector<AlertLabel>* deferred) const;
    // Details, under DrawSurface's header. `reading` is the sample the lanes
    // would show, for the record's own figure in the title.
    // The Host View, under DrawSurface's header.
    void DrawHostView(Gdiplus::Graphics& graphics, const Layout& layout) const;
    void DrawDetails(Gdiplus::Graphics& graphics, const Layout& layout,
                     const telemetry::Sample* reading) const;
#ifdef GTG_FEATURE_CKP
    // The CKP block under Details' rows, when it fits; the line the pointer
    // is over, for the footer, or null.
    const details::WorkLine* DrawWorkBlock(Gdiplus::Graphics& graphics, float s,
                                           const details::Geometry& geometry, topapp::Column sort,
                                           const topapp::Details* table) const;
#endif
    // An app name over a curve: drawn now, or listed in `deferred` for the
    // desktop to draw over pixels it keeps.
    void FloatName(Gdiplus::Graphics& graphics, topapp::Record record, const Gdiplus::RectF& band,
                   float em_px, const Gdiplus::Color& accent, float scale, std::uint64_t now_ms,
                   std::vector<AlertLabel>* deferred) const;
    void DrawFoldControl(Gdiplus::Graphics& graphics, const Layout& layout,
                         HeaderMode header) const;
    // One marquee frame on the desktop: the last render's pixels with the
    // labels drawn again where they are now.
    void RenderMarqueeFrame() noexcept;
    void StopMarquee() noexcept;
    // The pointer is over the window now: wake the header if it was idle.
    void NotePointer() noexcept;
    // On the refresh tick: decide whether the header is idle.
    void UpdateHeaderIdle(std::uint64_t now_ms) noexcept;
    [[nodiscard]] bool Render() noexcept;

    static constexpr int kWidthDip = 388;
    static constexpr int kHeightDip = 330;
    static constexpr int kDragHeightDip = 25;
    static constexpr std::uint64_t kVisibleDurationMs = 30'000;
    static constexpr std::uint64_t kRenderIntervalMs = 500;
    static constexpr UINT_PTR kRefreshTimerId = 1;
    static constexpr UINT_PTR kTopmostRepairTimerId = 2;
    static constexpr UINT_PTR kActionTimerId = 3;
    // Runs only while a name too long for its box is on the visible desktop
    // OSD. The 500 ms render timer is unchanged. Six ticks of the 15.6 ms
    // system timer, about 10.7 fps (owner: at most 10-15); an interval that is
    // not a whole number of ticks is rounded up, which is how 33 ms became 47.
    static constexpr UINT_PTR kMarqueeTimerId = 4;
    static constexpr UINT kMarqueeIntervalMs = 93;
    // Fires once when an armed End or Force lapses, to draw it disarmed.
    static constexpr UINT_PTR kConfirmTimerId = 5;
    // Coarse on purpose: this poll only notices that the work finished and
    // that the floor elapsed. The animation runs on the indicator own timer.
    static constexpr UINT kActionPollIntervalMs = 50;
    static constexpr UINT kInitialTopmostRepairDelayMs = 350;
    static constexpr UINT kFollowupTopmostRepairDelayMs = 1'200;

    HWND notification_window_{nullptr};
    // See SetSuppressed.
    bool suppressed_{};
    bool wanted_while_suppressed_{};
    OverlayMark overlay_mark_{OverlayMark::None};
    std::uint64_t overlay_refusal_until_ms_{};
    compact::Gesture overlay_gesture_;
    // Set when the OSD comes back from behind the overlay: the reader has just
    // left a game and may want to move it, so the header shows its buttons,
    // not the clock, until the pointer has visited once.
    bool awake_after_overlay_{};
    static constexpr std::uint64_t kOverlayRefusalFlashMs = 600;
    const telemetry::History* history_{nullptr};
    const fps::History* fps_history_{nullptr};
    int trigger_temperature_c_{85};
    int safe_power_w_{300};
    std::optional<double> maximum_power_w_;
    std::optional<double> current_power_limit_w_;
    std::wstring status_{L"保護狀態初始化中"};
    OsdVisual visual_{OsdVisual::Neutral};
    // Default off like FPS: MainDialog applies the stored preference.
    compact::Layout layout_{};
    bool compact_locked_{true};
    // 0 means follow the display, which is what every install did before this
    // existed and is still the default.
    int scale_percent_{};
    bool ram_enabled_{false};
    bool host_memory_low_{false};
    const sysmem::History* ram_history_{nullptr};
    const net::History* net_history_{nullptr};
    bool net_enabled_{false};
    bool hosts_enabled_{false};
    compact::RecordMask unsourced_{0};
    int background_opacity_{compact::kOriginalOpacityPercent};
    osd_hosts::View hosts_;
    // Open while set: the host whose page is shown. A host that is no longer
    // paired gives way to the first one.
    std::optional<std::uint64_t> host_view_peer_;
    // Set while the Host View has borrowed the expanded shape from a cell.
    bool host_view_from_compact_{};
    compact::Gesture host_view_gesture_;
    host_view::Hit host_view_pressed_{};
    bool fps_enabled_{false};
    fps::Snapshot fps_snapshot_{};
    topapp::Board top_apps_{};

    // A name that moves, laid out once: where its plate and its window are,
    // and its text drawn alone into a strip, so a frame composites the strip
    // instead of laying the text out again.
    struct MarqueeStrip {
        AlertLabel label;
        float window_x{};
        float window_y{};
        float window_width{};
        float window_height{};
        float text_width{};
        int pixels_width{};
        int pixels_height{};
        std::vector<std::uint8_t> pixels;   // premultiplied BGRA, the text alone
    };

    // What the marquee needs between renders: the moving names, and the last
    // render's pixels with everything but their text. Empty unless a name is
    // moving.
    std::vector<MarqueeStrip> marquee_strips_;
    std::vector<std::uint8_t> marquee_base_;
    int marquee_base_width_{};
    int marquee_base_height_{};
    std::uint64_t marquee_base_serial_{};
    bool marquee_running_{};
    // The surface frames are drawn into, kept between frames: re-creating it
    // and copying the whole base each frame was most of what a frame cost.
    // Refreshed from the base once per render.
    HDC marquee_dc_{};
    HBITMAP marquee_bitmap_{};
    HGDIOBJ marquee_previous_{};
    void* marquee_pixels_{};
    int marquee_surface_width_{};
    int marquee_surface_height_{};
    std::uint64_t marquee_surface_serial_{};
    void ReleaseMarqueeSurface() noexcept;
    OsdDragHandle drag_handle_;
    bool synchronizing_position_{false};
    bool refresh_pending_{false};
    bool session_notifications_registered_{false};
    HPOWERNOTIFY display_status_notification_{nullptr};
    std::optional<DWORD> display_status_;
    std::wstring topmost_repair_reason_;
    unsigned int topmost_repair_passes_remaining_{};
    telemetry::Freshness freshness_{};   // evaluated once per refresh
    std::uint64_t recovered_until_ms_{};
    std::uint64_t next_zorder_check_ms_{};
    std::uint64_t last_zorder_repair_ms_{};
    HWND previous_obstruction_{};
    bool session_locked_{};
    std::uint64_t last_render_error_ms_{};
    DWORD render_error_{};
    bool render_failed_{};
};

}  // namespace gtg::tray
