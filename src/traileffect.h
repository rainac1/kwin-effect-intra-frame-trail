#pragma once

#include "arraytrailrenderer.h"
#include "motionblurrenderer.h"
#include "trailsample.h"

#include <kwin/effect/effect.h>
#include <kwin/input_event_spy.h>

#include <QImage>
#include <QPointF>
#include <QSize>
#include <QSizeF>

#include <memory>
#include <vector>

namespace KWin
{

class Cursor;
class CursorSource;
class GLFramebuffer;
class GLTexture;

/**
 * Coordinates intra-frame pointer sampling, cursor texture caching, damage
 * tracking, and independent trail renderers (motion blur + cursor array).
 *
 * Samples are taken from the input event stream (KWin::InputEventSpy), stored
 * in per-output ring buffers (and a non-destructive history for capture views),
 * and dispatched once per frame to each enabled trail renderer:
 * 1. ArrayTrailRenderer (underneath)
 * 2. MotionBlurRenderer (on top of cursor array)
 * Both renderers are completely decoupled and independently toggleable. By
 * default they act as companion trails behind the real hardware/software
 * cursor; when HideSystemCursor is enabled, the effect hides KWin's system
 * cursor so each renderer performs its own complete rendering (array renders
 * the head cursor itself; motion blur renders the full unmasked streak and
 * converges to a crisp cursor when stationary).
 */
class TrailEffect : public Effect, public InputEventSpy
{
    Q_OBJECT

public:
    TrailEffect();
    ~TrailEffect() override;

    void reconfigure(ReconfigureFlags flags) override;
    void prePaintScreen(ScreenPrePaintData &data) override;
    bool paintScreen(const RenderTarget &renderTarget,
                     const RenderViewport &viewport,
                     int mask,
                     const Region &deviceRegion,
                     LogicalOutput *screen) override;
    void postPaintScreen() override;
    bool isActive() const override;
    bool blocksDirectScanout() const override;
    int requestedEffectChainPosition() const override;

    // KWin::InputEventSpy
    void pointerMotion(PointerMotionEvent *event) override;

private:
    /**
     * Per output painting state; KWin paints each output in its own pass, with
     * its own sample buffer, viewport and damage accounting.
     */
    struct OutputFrameState
    {
        OutputFrameState();

        /**
         * Samples produced since the last frame that was actually drawn by this
         * output. Per output, because one composited frame of one output
         * consumes every sample it sees.
         */
        Trail::SampleRing ring;
        /** Decoupled per-output state for each trail renderer. */
        ArrayTrailRenderer::ViewState arrayState;
        MotionBlurRenderer::ViewState motionBlurState;
        /**
         * Cursor geometry the samples of this frame were selected and damaged
         * with. Stored per frame so that a cursor change processed between
         * prePaintScreen() and paintScreen(), or for another output, cannot
         * make the drawn geometry differ from the damaged geometry.
         */
        Trail::CursorShape cursorShape;
        /** Area covered by all active trail renderers in this frame (logical coords). */
        Region damage;
        /** Area covered by all active trail renderers in the previous frame. */
        Region previousDamage;
        /** Start of the sampling window used by the last collected frame. */
        Trail::TimeUs lastCollect = 0;
        /** Real cursor position snapshotted in prePaintScreen() for head masking. */
        QPointF headPos;
        bool hasHead = false;
        /**
         * True once pointerMotion() has already scheduled a repaint for this
         * output during the current frame interval; cleared on prePaintScreen().
         */
        bool repaintPending = false;
        /**
         * True while this output's frames are presented in adaptive sync mode,
         * in which case the trail is not drawn. Read from the frame that is
         * being prepared; see prePaintScreen().
         */
        bool vrrActive = false;
    };

    struct OutputEntry
    {
        LogicalOutput *screen = nullptr;
        std::unique_ptr<OutputFrameState> state;
    };

    /**
     * Per capture-view painting state (PipeWire screencast streams, screenshots).
     *
     * Kept strictly separate from OutputFrameState so capture passes never
     * consume an output's SampleRing, corrupt an output's previousDamage, or
     * interfere with VRR / direct-scanout decisions. Samples are read
     * non-destructively from m_captureHistory using lastSeq.
     */
    struct CaptureViewState
    {
        RenderView *view = nullptr;
        ArrayTrailRenderer::ViewState arrayState;
        MotionBlurRenderer::ViewState motionBlurState;
        Trail::CursorShape cursorShape;
        Region damage;
        Region previousDamage;
        std::uint64_t lastSeq = 0;
        QPointF headPos;
        bool hasHead = false;
    };

    /**
     * What the cached texture and m_cursorShape were built from.
     *
     * These are the cheap properties of the cursor; comparing them every frame
     * is what lets the effect notice a changed cursor without fetching its
     * image, which is expensive when a client provides the cursor contents.
     */
    struct CursorImageState
    {
        const CursorSource *source = nullptr;
        QSizeF size;
        QPointF hotspot;
        double surfaceScale = 0.0;
    };

    struct CachedTexture
    {
        qint64 key = 0;
        QSize size;
        std::unique_ptr<GLTexture> texture;
    };

    OutputFrameState *findFrame(LogicalOutput *screen);
    const OutputFrameState *findFrame(LogicalOutput *screen) const;
    OutputFrameState &findOrCreateFrame(LogicalOutput *screen);

    CaptureViewState *findCaptureView(RenderView *view);
    const CaptureViewState *findCaptureView(RenderView *view) const;
    CaptureViewState &findOrCreateCaptureView(RenderView *view);

    /** Prepare a non-output capture render pass (PipeWire screencast, screenshot). */
    void prePaintCapture(ScreenPrePaintData &data);

    /** Maximum scale across all known outputs (for crisp GPU cursor rendering). */
    double maxOutputScale() const;

    /** True when the pointer's own cursor changed shape, geometry, or scale. */
    bool cursorGeometryChanged(double targetScale) const;

    /** Refresh the cached cursor shape and GPU texture without CPU readback. */
    void refreshCursorShape(RenderView *view, double targetScale);

    /** Render a Wayland SurfaceCursorSource directly into m_surfaceCursorFbo. */
    bool renderCursorItemToTexture(const Cursor *cursor, RenderView *view, double scale);

    /** Look up or upload a QImage-backed cursor texture in the small LRU cache. */
    GLTexture *getOrUploadCachedTexture(const QImage &image);

    /** Keep KWin's hideCursor/showCursor reference count in sync with config. */
    void syncSystemCursorVisibility();

    /** Schedule a repaint covering the current and previous cursor regions. */
    void scheduleCursorRepaint(bool respectPending);

    /** True when the master switch and at least one trail renderer are enabled. */
    bool anyFeatureEnabled() const noexcept;

    /** True when this frame can actually collect and paint cursor samples. */
    bool canDraw() const;

    /**
     * True when the render pass currently being prepared draws to an actual
     * output rather than into an offscreen capture target.
     */
    bool isOutputRenderPass(LogicalOutput *screen) const;

    /** Emit a periodic summary of the rendering work, for diagnostics. */
    void reportFrameStats(std::size_t cursorCount);

    /**
     * Diagnostics only: snapshot the framebuffer area that is about to be
     * painted, so that selfCheckAfter() can prove the draw reached it.
     */
    void selfCheckBefore(const Region &logicalDamage, double scale, const QSize &targetSize);

    /** Diagnostics only: report how many pixels the draw changed. */
    void selfCheckAfter();

    /** State of every output, stored contiguously for fast scan on hot paths. */
    std::vector<OutputEntry> m_frames;
    /** Non-destructive history shared by capture passes (screencast, screenshot). */
    Trail::SampleHistory m_captureHistory;
    /** Per capture-view state, cleaned up automatically on RenderView::destroyed. */
    std::vector<std::unique_ptr<CaptureViewState>> m_captureViews;
    /** Reusable scratch buffer for per-frame raw sample collection. */
    std::vector<Trail::Sample> m_rawSamples;

    RenderView *m_currentView = nullptr;
    LogicalOutput *m_currentScreen = nullptr;
    RenderView *m_currentCaptureView = nullptr;

    /** LRU cache for QImage-backed cursors (theme shapes and animated sprites). */
    std::vector<CachedTexture> m_textureCache;
    /** Reusable GPU target for SurfaceCursorSource (declared before its FBO). */
    std::unique_ptr<GLTexture> m_surfaceCursorTexture;
    std::unique_ptr<GLFramebuffer> m_surfaceCursorFbo;
    /** Non-owning pointer to whichever texture is currently active. */
    GLTexture *m_activeCursorTexture = nullptr;

    Trail::CursorShape m_cursorShape;
    CursorImageState m_cursorImageState;
    bool m_cursorDirty = true;

    /** Independent, decoupled trail renderers. */
    MotionBlurRenderer m_motionBlurRenderer;
    ArrayTrailRenderer m_arrayRenderer;

    /**
     * Output whose frame is currently being prepared and has to composite the
     * trail, or nullptr when the frame may be a direct scanout.
     */
    LogicalOutput *m_scanoutBlockOutput = nullptr;

    bool m_blockDirectScanout = false;
    bool m_includeInCapture = true;
    bool m_hideSystemCursor = false;
    bool m_systemCursorHidden = false;
    bool m_enabled = true;

    // Diagnostics only.
    Trail::TimeUs m_statsSince = 0;
    std::uint64_t m_statsFrames = 0;
    std::uint64_t m_statsCursors = 0;
    bool m_selfCheck = false;
    QRect m_selfCheckRect;
    std::vector<unsigned char> m_selfCheckBefore;
    std::vector<unsigned char> m_selfCheckAfter;
    Trail::TimeUs m_selfCheckReported = 0;
};

} // namespace KWin
