/*
    Coordinates intra-frame pointer sampling and dispatches rendering to
    independent, decoupled trail renderers (motion blur and cursor array).
    See docs/DESIGN.md for the reasoning behind the rendering and damage
    strategy.
*/

#include "traileffect.h"

#include <kwin/core/colorspace.h>
#include <kwin/core/output.h>
#include <kwin/core/renderbackend.h>
#include <kwin/core/rendertarget.h>
#include <kwin/core/renderviewport.h>
#include <kwin/cursor.h>
#include <kwin/cursorsource.h>
#include <kwin/effect/effecthandler.h>
#include <kwin/effect/globals.h>
#include <kwin/input.h>
#include <kwin/input_event.h>
#include <kwin/opengl/glframebuffer.h>
#include <kwin/opengl/gltexture.h>
#include <kwin/scene/item.h>
#include <kwin/scene/itemrenderer.h>
#include <kwin/scene/scene.h>
#include <kwin/scene/workspacescene.h>

#include <KConfigGroup>
#include <KSharedConfig>
#include <QLoggingCategory>

#include <algorithm>
#include <cmath>
#include <ctime>

Q_LOGGING_CATEGORY(TRAIL, "kwin_effect_trail")

namespace KWin
{

namespace
{

/** Assumed frame interval before the output refresh rate is known (60 Hz). */
constexpr Trail::TimeUs kDefaultFrameIntervalUs = 16667;
constexpr Trail::TimeUs kMinFrameIntervalUs = 1000;
constexpr Trail::TimeUs kMaxFrameIntervalUs = 100'000;

/**
 * Upper bound for a sample timestamp to be considered usable. libinput reports
 * CLOCK_MONOTONIC microseconds, but other backends (e.g. X11 events) may report
 * zero or a completely different clock; samples outside this window fall back
 * to the time at which the effect observed them.
 */
constexpr Trail::TimeUs kMaxPlausibleEventAgeUs = 1'000'000;

constexpr bool kDefaultBlockDirectScanout = false;
constexpr bool kDefaultIncludeInCapture = true;
constexpr bool kDefaultHideSystemCursor = false;
constexpr int kMinCaptureExtentPx = 16;

constexpr std::size_t kRingCapacity = 1024;
constexpr std::size_t kMaxCachedTextures = 32;
constexpr int kMaxSurfaceCursorSize = 512;

/** Diagnostics are summarised at most this often. */
constexpr Trail::TimeUs kStatsIntervalUs = 2'000'000;

/**
 * Current time on the clock used by libinput for event timestamps, so that
 * sample timestamps and frame boundaries are directly comparable.
 */
Trail::TimeUs monotonicNowUs()
{
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return Trail::TimeUs(ts.tv_sec) * 1'000'000 + Trail::TimeUs(ts.tv_nsec) / 1000;
}

/** KWin::Region operates on its own integer rectangle type. */
Rect toIntRect(const QRectF &rect)
{
    return RectF(rect).toAlignedRect();
}

Trail::TimeUs frameIntervalFromView(const RenderView *view, const LogicalOutput *screen = nullptr)
{
    uint refreshRateMHz = view ? view->refreshRate() : 0;
    if (refreshRateMHz == 0 && screen) {
        refreshRateMHz = screen->refreshRate();
    }
    if (refreshRateMHz == 0) {
        return kDefaultFrameIntervalUs;
    }
    return std::clamp<Trail::TimeUs>(1'000'000'000ULL / refreshRateMHz, kMinFrameIntervalUs, kMaxFrameIntervalUs);
}

void preprocessItemTree(Item *item, ItemRenderer *renderer)
{
    if (!item || !renderer) {
        return;
    }
    item->preprocess(renderer);
    for (Item *child : item->childItems()) {
        preprocessItemTree(child, renderer);
    }
}

} // namespace

TrailEffect::OutputFrameState::OutputFrameState()
    : ring(kRingCapacity)
{
}

TrailEffect::TrailEffect()
    : m_captureHistory(kRingCapacity)
{
    input()->installInputEventSpy(this);

    connect(effects, &EffectsHandler::cursorShapeChanged, this, [this] {
        m_cursorDirty = true;
        if (m_systemCursorHidden) {
            scheduleCursorRepaint(false);
        }
    });

    if (Cursors *cursors = Cursors::self()) {
        connect(cursors, &Cursors::currentCursorChanged, this, [this] {
            m_cursorDirty = true;
            if (m_systemCursorHidden) {
                scheduleCursorRepaint(false);
            }
        });
        connect(cursors, &Cursors::positionChanged, this, [this] {
            if (m_systemCursorHidden) {
                scheduleCursorRepaint(true);
            }
        });
    }

    connect(effects, &EffectsHandler::screenAdded, this, [this](LogicalOutput *screen) {
        findOrCreateFrame(screen);
    });
    connect(effects, &EffectsHandler::screenRemoved, this, [this](LogicalOutput *screen) {
        std::erase_if(m_frames, [screen](const OutputEntry &entry) {
            return entry.screen == screen;
        });
        if (m_scanoutBlockOutput == screen) {
            m_scanoutBlockOutput = nullptr;
        }
        if (m_currentScreen == screen) {
            m_currentScreen = nullptr;
        }
    });

    m_rawSamples.reserve(kRingCapacity);

    m_selfCheck = qEnvironmentVariableIntValue("TRAIL_KWIN_SELFCHECK") == 1;
    reconfigure(ReconfigureAll);
}

TrailEffect::~TrailEffect()
{
    if (m_systemCursorHidden && effects) {
        effects->showCursor();
        m_systemCursorHidden = false;
        for (const OutputEntry &entry : m_frames) {
            if (!entry.state->previousDamage.isEmpty()) {
                effects->addRepaint(entry.state->previousDamage);
            }
        }
    }

    effects->makeOpenGLContextCurrent();
    m_arrayRenderer.cleanupGL();
    m_motionBlurRenderer.cleanupGL();
    m_surfaceCursorFbo.reset();
    m_surfaceCursorTexture.reset();
    m_textureCache.clear();
    m_activeCursorTexture = nullptr;
}

TrailEffect::OutputFrameState *TrailEffect::findFrame(LogicalOutput *screen)
{
    for (OutputEntry &entry : m_frames) {
        if (entry.screen == screen) {
            return entry.state.get();
        }
    }
    return nullptr;
}

const TrailEffect::OutputFrameState *TrailEffect::findFrame(LogicalOutput *screen) const
{
    for (const OutputEntry &entry : m_frames) {
        if (entry.screen == screen) {
            return entry.state.get();
        }
    }
    return nullptr;
}

TrailEffect::OutputFrameState &TrailEffect::findOrCreateFrame(LogicalOutput *screen)
{
    if (OutputFrameState *existing = findFrame(screen)) {
        return *existing;
    }
    auto state = std::make_unique<OutputFrameState>();
    OutputFrameState &ref = *state;
    m_frames.push_back(OutputEntry{
        .screen = screen,
        .state = std::move(state),
    });
    return ref;
}

TrailEffect::CaptureViewState *TrailEffect::findCaptureView(RenderView *view)
{
    for (const std::unique_ptr<CaptureViewState> &entry : m_captureViews) {
        if (entry->view == view) {
            return entry.get();
        }
    }
    return nullptr;
}

const TrailEffect::CaptureViewState *TrailEffect::findCaptureView(RenderView *view) const
{
    for (const std::unique_ptr<CaptureViewState> &entry : m_captureViews) {
        if (entry->view == view) {
            return entry.get();
        }
    }
    return nullptr;
}

TrailEffect::CaptureViewState &TrailEffect::findOrCreateCaptureView(RenderView *view)
{
    if (CaptureViewState *existing = findCaptureView(view)) {
        return *existing;
    }
    auto state = std::make_unique<CaptureViewState>();
    state->view = view;
    CaptureViewState &ref = *state;
    m_captureViews.push_back(std::move(state));

    connect(view, &QObject::destroyed, this, [this, view] {
        std::erase_if(m_captureViews, [view](const std::unique_ptr<CaptureViewState> &entry) {
            return entry->view == view;
        });
        if (m_currentCaptureView == view) {
            m_currentCaptureView = nullptr;
        }
        if (m_currentView == view) {
            m_currentView = nullptr;
        }
    });
    return ref;
}

double TrailEffect::maxOutputScale() const
{
    double maxScale = 1.0;
    for (const LogicalOutput *screen : effects->screens()) {
        if (screen) {
            maxScale = std::max(maxScale, double(screen->scale()));
        }
    }
    return maxScale;
}

void TrailEffect::syncSystemCursorVisibility()
{
    const bool shouldHide = m_hideSystemCursor && anyFeatureEnabled();
    if (shouldHide == m_systemCursorHidden) {
        return;
    }
    if (shouldHide) {
        effects->hideCursor();
        m_systemCursorHidden = true;
    } else {
        effects->showCursor();
        m_systemCursorHidden = false;
    }
}

void TrailEffect::scheduleCursorRepaint(bool respectPending)
{
    Region cursorRegion;
    if (Cursor *cursor = Cursors::self()->currentCursor()) {
        const QPointF pos = cursor->pos();
        if (m_cursorShape.isValid()) {
            const Trail::Sample sample{.x = float(pos.x()), .y = float(pos.y()), .time = 0, .warp = false};
            const Rect shapeRect = toIntRect(Trail::cursorRect(sample, m_cursorShape));
            if (!shapeRect.isEmpty()) {
                cursorRegion += shapeRect;
            }
        }
        const Rect geomRect = cursor->geometry().toAlignedRect();
        if (!geomRect.isEmpty()) {
            cursorRegion += geomRect;
        }
    }

    Region repaintRegion;
    for (OutputEntry &entry : m_frames) {
        OutputFrameState &frame = *entry.state;
        if (respectPending && frame.repaintPending) {
            continue;
        }
        bool outputNeedsRepaint = false;
        if (!cursorRegion.isEmpty() && (!entry.screen || cursorRegion.intersects(entry.screen->geometry()))) {
            repaintRegion += cursorRegion;
            outputNeedsRepaint = true;
        }
        if (!frame.previousDamage.isEmpty()) {
            repaintRegion += frame.previousDamage;
            outputNeedsRepaint = true;
        }
        if (outputNeedsRepaint) {
            frame.repaintPending = true;
        }
    }

    if (!repaintRegion.isEmpty()) {
        effects->addRepaint(repaintRegion);
    }
}

void TrailEffect::reconfigure(ReconfigureFlags flags)
{
    Q_UNUSED(flags)

    const KConfigGroup config = KSharedConfig::openConfig()->group(QStringLiteral("Effect-trail"));
    m_enabled = config.readEntry("Enabled", true);
    m_hideSystemCursor = config.readEntry("HideSystemCursor", kDefaultHideSystemCursor);
    m_blockDirectScanout = config.readEntry("BlockDirectScanout", kDefaultBlockDirectScanout);
    m_includeInCapture = config.readEntry("IncludeInCapture", kDefaultIncludeInCapture);

    m_arrayRenderer.configure(config);
    m_motionBlurRenderer.configure(config);

    if (!m_enabled || !m_motionBlurRenderer.isEnabled()) {
        for (OutputEntry &entry : m_frames) {
            m_motionBlurRenderer.resetViewState(entry.state->motionBlurState);
        }
        for (std::unique_ptr<CaptureViewState> &capture : m_captureViews) {
            m_motionBlurRenderer.resetViewState(capture->motionBlurState);
        }
    }

    for (LogicalOutput *screen : effects->screens()) {
        findOrCreateFrame(screen);
    }

    const bool wasHidden = m_systemCursorHidden;
    syncSystemCursorVisibility();

    bool hasPendingErase = false;
    for (const OutputEntry &entry : m_frames) {
        if (!entry.state->previousDamage.isEmpty()) {
            hasPendingErase = true;
            break;
        }
    }

    if (anyFeatureEnabled() || wasHidden != m_systemCursorHidden || hasPendingErase) {
        effects->addRepaintFull();
    }
}

void TrailEffect::pointerMotion(PointerMotionEvent *event)
{
    if (!anyFeatureEnabled()) {
        return;
    }

    const Trail::TimeUs now = monotonicNowUs();

    Trail::TimeUs time = Trail::TimeUs(event->timestamp.count());
    if (time == 0 || time > now || now - time > kMaxPlausibleEventAgeUs) {
        time = now;
    }

    const Trail::Sample sample{
        .x = float(event->position.x()),
        .y = float(event->position.y()),
        .time = time,
        .warp = event->warp,
    };

    const QRectF sampleRect = m_cursorShape.isValid()
        ? Trail::cursorRect(sample, m_cursorShape)
        : QRectF(sample.x - 1.0, sample.y - 1.0, 2.0, 2.0);
    const Rect intRect = toIntRect(sampleRect);

    m_captureHistory.push(sample);

    Region repaintRegion;
    for (OutputEntry &entry : m_frames) {
        OutputFrameState &frame = *entry.state;
        frame.ring.push(sample);
        if (!frame.repaintPending) {
            if (!entry.screen || entry.screen->geometry().intersects(intRect)) {
                frame.repaintPending = true;
                repaintRegion += intRect;
            } else if (m_systemCursorHidden && !frame.previousDamage.isEmpty()) {
                frame.repaintPending = true;
                repaintRegion += frame.previousDamage;
            }
        }
    }

    if (!repaintRegion.isEmpty()) {
        effects->addRepaint(repaintRegion);
    }
}

void TrailEffect::prePaintCapture(ScreenPrePaintData &data)
{
    if (!data.view) {
        return;
    }

    const RectF viewRect = data.view->viewport();
    const QSize viewDeviceSize = data.view->deviceSize();
    if (viewRect.width() < kMinCaptureExtentPx || viewRect.height() < kMinCaptureExtentPx
        || viewDeviceSize.width() < kMinCaptureExtentPx || viewDeviceSize.height() < kMinCaptureExtentPx) {
        return;
    }

    if (!anyFeatureEnabled() || !m_includeInCapture) {
        if (CaptureViewState *existing = findCaptureView(data.view)) {
            m_arrayRenderer.clearFrame(existing->arrayState);
            m_motionBlurRenderer.resetViewState(existing->motionBlurState);
            if (!existing->previousDamage.isEmpty()) {
                m_currentCaptureView = data.view;
                existing->damage = Region();
                data.paint += existing->previousDamage;
            }
        }
        return;
    }

    CaptureViewState &capture = findOrCreateCaptureView(data.view);
    m_currentCaptureView = data.view;

    const double targetScale = std::max(maxOutputScale(), double(data.view->scale()));
    if (m_cursorDirty || !m_activeCursorTexture || !m_cursorShape.isValid() || cursorGeometryChanged(targetScale)) {
        effects->makeOpenGLContextCurrent();
        refreshCursorShape(data.view, targetScale);
        m_cursorDirty = false;
    }

    capture.cursorShape = m_cursorShape;
    Cursor *cursor = Cursors::self()->currentCursor();
    capture.hasHead = cursor && (m_systemCursorHidden || !Cursors::self()->isCursorHidden());
    capture.headPos = capture.hasHead ? cursor->pos() : QPointF();

    const OutputFrameState *outputFrame = data.screen ? findFrame(data.screen) : nullptr;
    const bool vrrActive = outputFrame && outputFrame->vrrActive;

    capture.damage = Region();

    if (!canDraw() || (vrrActive && !m_systemCursorHidden)) {
        m_arrayRenderer.clearFrame(capture.arrayState);
        m_motionBlurRenderer.resetViewState(capture.motionBlurState);
        capture.lastSeq = m_captureHistory.writeSequence();
    } else if (vrrActive) {
        // Stand down trail rendering during VRR, but keep rendering the crisp
        // stationary cursor when we are hiding KWin's system cursor.
        m_motionBlurRenderer.resetViewState(capture.motionBlurState);
        capture.lastSeq = m_captureHistory.writeSequence();

        const Trail::TimeUs now = monotonicNowUs();
        const Trail::TimeUs captureIntervalUs = frameIntervalFromView(data.view, data.screen);
        const Trail::FrameInput input{
            .rawSamples = {},
            .cursorShape = capture.cursorShape,
            .hasHead = capture.hasHead,
            .headPos = capture.headPos,
            .hideSystemCursor = true,
            .frameTimeUs = now,
            .frameIntervalUs = captureIntervalUs,
            .viewBounds = QRectF(viewRect.x(), viewRect.y(), viewRect.width(), viewRect.height()),
        };

        if (m_motionBlurRenderer.isEnabled()) {
            capture.damage |= m_motionBlurRenderer.prepareFrame(capture.motionBlurState, input);
        }
        if (m_arrayRenderer.isEnabled()) {
            capture.damage |= m_arrayRenderer.prepareFrame(capture.arrayState, input);
        } else {
            m_arrayRenderer.clearFrame(capture.arrayState);
        }
    } else {
        const Trail::TimeUs now = monotonicNowUs();
        const Trail::TimeUs captureIntervalUs = frameIntervalFromView(data.view, data.screen);
        const Trail::TimeUs windowUs = (capture.lastSeq == 0)
            ? captureIntervalUs
            : std::min<Trail::TimeUs>(captureIntervalUs * 2, kMaxFrameIntervalUs);
        const Trail::TimeUs minTime = now > windowUs ? now - windowUs : 0;

        m_rawSamples.resize(kRingCapacity);
        std::uint64_t nextSeq = capture.lastSeq;
        const std::size_t count = m_captureHistory.collectSince(
            capture.lastSeq, minTime, m_rawSamples.data(), kRingCapacity, &nextSeq);
        m_rawSamples.resize(count);
        capture.lastSeq = nextSeq;

        const Trail::FrameInput input{
            .rawSamples = m_rawSamples,
            .cursorShape = capture.cursorShape,
            .hasHead = capture.hasHead,
            .headPos = capture.headPos,
            .hideSystemCursor = m_systemCursorHidden,
            .frameTimeUs = now,
            .frameIntervalUs = captureIntervalUs,
            .viewBounds = QRectF(viewRect.x(), viewRect.y(), viewRect.width(), viewRect.height()),
        };

        if (m_motionBlurRenderer.isEnabled()) {
            capture.damage |= m_motionBlurRenderer.prepareFrame(capture.motionBlurState, input);
        } else {
            m_motionBlurRenderer.resetViewState(capture.motionBlurState);
        }

        if (m_arrayRenderer.isEnabled()) {
            capture.damage |= m_arrayRenderer.prepareFrame(capture.arrayState, input);
        } else {
            m_arrayRenderer.clearFrame(capture.arrayState);
        }
    }

    Region damage = capture.previousDamage;
    damage |= capture.damage;
    if (!damage.isEmpty()) {
        data.paint += damage;
    }
}

void TrailEffect::prePaintScreen(ScreenPrePaintData &data)
{
    m_currentView = data.view;
    m_currentCaptureView = nullptr;
    if (!isOutputRenderPass(data.screen)) {
        m_currentScreen = nullptr;
        prePaintCapture(data);
        effects->prePaintScreen(data);
        return;
    }
    m_currentScreen = data.screen;

    const Trail::TimeUs now = monotonicNowUs();
    OutputFrameState &frame = findOrCreateFrame(data.screen);
    frame.repaintPending = false;

    const double targetScale = std::max(maxOutputScale(), data.view ? double(data.view->scale()) : 1.0);

    if (anyFeatureEnabled()
        && (m_cursorDirty || !m_activeCursorTexture || !m_cursorShape.isValid() || cursorGeometryChanged(targetScale))) {
        effects->makeOpenGLContextCurrent();
        refreshCursorShape(data.view, targetScale);
        m_cursorDirty = false;
    }

    frame.cursorShape = m_cursorShape;
    Cursor *cursor = Cursors::self()->currentCursor();
    frame.hasHead = cursor && (m_systemCursorHidden || !Cursors::self()->isCursorHidden());
    frame.headPos = frame.hasHead ? cursor->pos() : QPointF();

    const bool vrrActive = data.frame && (data.frame->presentationMode() == PresentationMode::AdaptiveSync
                                          || data.frame->presentationMode() == PresentationMode::AdaptiveAsync);
    if (vrrActive != frame.vrrActive) {
        frame.vrrActive = vrrActive;
        qCDebug(TRAIL) << (vrrActive ? "trail off: the frame is presented with adaptive sync"
                                     : "trail on: adaptive sync is not in force");
    }

    const Trail::TimeUs frameIntervalUs = frameIntervalFromView(data.view);
    const bool drawable = canDraw();
    frame.damage = Region();

    if (!drawable) {
        m_arrayRenderer.clearFrame(frame.arrayState);
        m_motionBlurRenderer.resetViewState(frame.motionBlurState);
    } else if (vrrActive) {
        frame.ring.reset();
        m_motionBlurRenderer.resetViewState(frame.motionBlurState);
        if (!m_systemCursorHidden) {
            m_arrayRenderer.clearFrame(frame.arrayState);
        } else {
            // Keep the cursor visible while standing down the trail during VRR.
            const Rect screenGeo = data.screen->geometry();
            const Trail::FrameInput input{
                .rawSamples = {},
                .cursorShape = frame.cursorShape,
                .hasHead = frame.hasHead,
                .headPos = frame.headPos,
                .hideSystemCursor = true,
                .frameTimeUs = now,
                .frameIntervalUs = frameIntervalUs,
                .viewBounds = QRectF(screenGeo.x(), screenGeo.y(), screenGeo.width(), screenGeo.height()),
            };

            if (m_motionBlurRenderer.isEnabled()) {
                frame.damage |= m_motionBlurRenderer.prepareFrame(frame.motionBlurState, input);
            }
            if (m_arrayRenderer.isEnabled()) {
                frame.damage |= m_arrayRenderer.prepareFrame(frame.arrayState, input);
            } else {
                m_arrayRenderer.clearFrame(frame.arrayState);
            }
        }
    } else {
        Trail::TimeUs since = frame.lastCollect;
        if (since == 0) {
            since = now > frameIntervalUs ? now - frameIntervalUs : 0;
        }

        m_rawSamples.resize(kRingCapacity);
        const std::size_t count = frame.ring.collect(since, m_rawSamples.data(), kRingCapacity);
        m_rawSamples.resize(count);

        if (!m_rawSamples.empty()) {
            frame.lastCollect = std::max(frame.lastCollect, m_rawSamples.back().time);
        }

        const Rect screenGeo = data.screen->geometry();
        const Trail::FrameInput input{
            .rawSamples = m_rawSamples,
            .cursorShape = frame.cursorShape,
            .hasHead = frame.hasHead,
            .headPos = frame.headPos,
            .hideSystemCursor = m_systemCursorHidden,
            .frameTimeUs = now,
            .frameIntervalUs = frameIntervalUs,
            .viewBounds = QRectF(screenGeo.x(), screenGeo.y(), screenGeo.width(), screenGeo.height()),
        };

        if (m_motionBlurRenderer.isEnabled()) {
            frame.damage |= m_motionBlurRenderer.prepareFrame(frame.motionBlurState, input);
        } else {
            m_motionBlurRenderer.resetViewState(frame.motionBlurState);
        }

        if (m_arrayRenderer.isEnabled()) {
            frame.damage |= m_arrayRenderer.prepareFrame(frame.arrayState, input);
        } else {
            m_arrayRenderer.clearFrame(frame.arrayState);
        }
    }

    Region damage = frame.previousDamage;
    damage |= frame.damage;
    if (!damage.isEmpty()) {
        data.paint += damage;
    }

    m_scanoutBlockOutput = (!frame.damage.isEmpty() || !frame.previousDamage.isEmpty()) ? data.screen : nullptr;

    effects->prePaintScreen(data);
}

bool TrailEffect::paintScreen(const RenderTarget &renderTarget,
                              const RenderViewport &viewport,
                              int mask,
                              const Region &deviceRegion,
                              LogicalOutput *screen)
{
    const bool painted = effects->paintScreen(renderTarget, viewport, mask, deviceRegion, screen);
    if (!painted) {
        return false;
    }

    if (!isOutputRenderPass(screen)) {
        if (!m_currentCaptureView) {
            return true;
        }
        CaptureViewState *capture = findCaptureView(m_currentCaptureView);
        if (!capture) {
            return true;
        }

        const Region currentDamage = capture->damage;
        capture->previousDamage = currentDamage;
        capture->damage = Region();

        const bool hasBlur = m_motionBlurRenderer.isEnabled() && capture->motionBlurState.hasBlur();
        const bool hasArray = m_arrayRenderer.isEnabled() && !capture->arrayState.samples.empty();
        if (!anyFeatureEnabled() || !m_includeInCapture || !effects->isOpenGLCompositing()
            || !renderTarget.framebuffer() || (!hasBlur && !hasArray)) {
            return true;
        }
        if (!m_activeCursorTexture || !capture->cursorShape.isValid()) {
            return true;
        }

        const TrailRenderContext renderCtx{
            .renderTarget = renderTarget,
            .viewport = viewport,
            .cursorTexture = m_activeCursorTexture,
            .cursorShape = capture->cursorShape,
            .hasHead = capture->hasHead,
            .headPos = capture->headPos,
            .hideSystemCursor = m_systemCursorHidden,
        };

        // Layering order: cursor array underneath, motion blur on top.
        if (hasArray) {
            m_arrayRenderer.paint(renderCtx, capture->arrayState);
        }
        if (hasBlur) {
            m_motionBlurRenderer.paint(renderCtx, capture->motionBlurState);
        }

        const bool needsErase = !m_systemCursorHidden
            ? !currentDamage.isEmpty()
            : ((hasArray && capture->arrayState.hasTrail) || (hasBlur && capture->motionBlurState.hasTrail()));
        if (needsErase && !currentDamage.isEmpty()) {
            effects->addRepaint(currentDamage);
        }
        return true;
    }

    OutputFrameState *framePtr = findFrame(screen);
    if (!framePtr) {
        return true;
    }
    OutputFrameState &frame = *framePtr;

    const Region currentDamage = frame.damage;
    frame.previousDamage = currentDamage;
    frame.damage = Region();

    const bool hasBlur = m_motionBlurRenderer.isEnabled() && frame.motionBlurState.hasBlur();
    const bool hasArray = m_arrayRenderer.isEnabled() && !frame.arrayState.samples.empty();
    if (!anyFeatureEnabled() || !effects->isOpenGLCompositing() || !renderTarget.framebuffer()
        || (!hasBlur && !hasArray)) {
        return true;
    }

    if (!m_activeCursorTexture || !frame.cursorShape.isValid()) {
        return true;
    }

    const TrailRenderContext renderCtx{
        .renderTarget = renderTarget,
        .viewport = viewport,
        .cursorTexture = m_activeCursorTexture,
        .cursorShape = frame.cursorShape,
        .hasHead = frame.hasHead,
        .headPos = frame.headPos,
        .hideSystemCursor = m_systemCursorHidden,
    };

    selfCheckBefore(currentDamage, viewport.scale(), renderTarget.size());

    // Layering order: cursor array underneath, motion blur on top.
    if (hasArray) {
        m_arrayRenderer.paint(renderCtx, frame.arrayState);
    }
    if (hasBlur) {
        m_motionBlurRenderer.paint(renderCtx, frame.motionBlurState);
    }

    const bool needsErase = !m_systemCursorHidden
        ? !currentDamage.isEmpty()
        : ((hasArray && frame.arrayState.hasTrail) || (hasBlur && frame.motionBlurState.hasTrail()));
    if (needsErase && !currentDamage.isEmpty()) {
        effects->addRepaint(currentDamage);
    }

    selfCheckAfter();
    reportFrameStats(frame.arrayState.samples.size());
    return true;
}

void TrailEffect::postPaintScreen()
{
    if (m_currentScreen) {
        if (OutputFrameState *frame = findFrame(m_currentScreen)) {
            frame->damage = Region();
            m_arrayRenderer.clearFrame(frame->arrayState);
            m_motionBlurRenderer.clearFrame(frame->motionBlurState);
        }
        m_currentScreen = nullptr;
    }
    if (m_currentCaptureView) {
        if (CaptureViewState *capture = findCaptureView(m_currentCaptureView)) {
            capture->damage = Region();
            m_arrayRenderer.clearFrame(capture->arrayState);
            m_motionBlurRenderer.clearFrame(capture->motionBlurState);
        }
        m_currentCaptureView = nullptr;
    }
    effects->postPaintScreen();
}

void TrailEffect::selfCheckBefore(const Region &logicalDamage, double scale, const QSize &targetSize)
{
    m_selfCheckRect = QRect();
    if (!m_selfCheck || logicalDamage.isEmpty()) {
        return;
    }

    const QRectF logical = QRectF(logicalDamage.boundingRect());
    const QRect rect = QRectF(logical.topLeft() * scale, logical.size() * scale).toAlignedRect()
        & QRect(QPoint(), targetSize);
    if (rect.isEmpty() || rect.width() * rect.height() > 1024 * 1024) {
        return;
    }
    m_selfCheckRect = rect;

    const std::size_t bytes = std::size_t(rect.width()) * std::size_t(rect.height()) * 4;
    m_selfCheckBefore.resize(bytes);
    m_selfCheckAfter.resize(bytes);

    GLint previousAlignment = 4;
    glGetIntegerv(GL_PACK_ALIGNMENT, &previousAlignment);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(rect.x(), rect.y(), rect.width(), rect.height(), GL_RGBA, GL_UNSIGNED_BYTE, m_selfCheckBefore.data());
    glPixelStorei(GL_PACK_ALIGNMENT, previousAlignment);
}

void TrailEffect::selfCheckAfter()
{
    if (!m_selfCheck || m_selfCheckRect.isEmpty()) {
        return;
    }

    GLint previousAlignment = 4;
    glGetIntegerv(GL_PACK_ALIGNMENT, &previousAlignment);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(m_selfCheckRect.x(), m_selfCheckRect.y(), m_selfCheckRect.width(), m_selfCheckRect.height(),
                 GL_RGBA, GL_UNSIGNED_BYTE, m_selfCheckAfter.data());
    glPixelStorei(GL_PACK_ALIGNMENT, previousAlignment);

    std::size_t changed = 0;
    for (std::size_t i = 0; i + 3 < m_selfCheckAfter.size(); i += 4) {
        if (m_selfCheckBefore[i] != m_selfCheckAfter[i]
            || m_selfCheckBefore[i + 1] != m_selfCheckAfter[i + 1]
            || m_selfCheckBefore[i + 2] != m_selfCheckAfter[i + 2]
            || m_selfCheckBefore[i + 3] != m_selfCheckAfter[i + 3]) {
            ++changed;
        }
    }

    const Trail::TimeUs now = monotonicNowUs();
    if (now - m_selfCheckReported >= kStatsIntervalUs) {
        m_selfCheckReported = now;
        const std::size_t total = std::size_t(m_selfCheckRect.width()) * std::size_t(m_selfCheckRect.height());
        qCDebug(TRAIL) << "selfcheck: pointer draw changed" << changed << "of" << total
                       << "pixels in" << m_selfCheckRect;
        if (changed == 0) {
            qCWarning(TRAIL) << "selfcheck: the pointer draw did not change any pixel";
        }
    }
}

bool TrailEffect::cursorGeometryChanged(double targetScale) const
{
    const Cursor *cursor = Cursors::self()->currentCursor();
    if (!cursor) {
        return true;
    }
    const CursorSource *source = cursor->source();
    if (source != m_cursorImageState.source
        || cursor->rect().size() != m_cursorImageState.size
        || cursor->hotspot() != m_cursorImageState.hotspot) {
        return true;
    }
    if (qobject_cast<const SurfaceCursorSource *>(source)
        && std::abs(targetScale - m_cursorImageState.surfaceScale) > 1e-3) {
        return true;
    }
    return false;
}

GLTexture *TrailEffect::getOrUploadCachedTexture(const QImage &image)
{
    const qint64 key = qint64(image.cacheKey());
    const QSize size = image.size();

    for (auto it = m_textureCache.begin(); it != m_textureCache.end(); ++it) {
        if (it->key == key && it->size == size) {
            if (std::next(it) != m_textureCache.end()) {
                std::rotate(it, std::next(it), m_textureCache.end());
            }
            return m_textureCache.back().texture.get();
        }
    }

    std::unique_ptr<GLTexture> texture = GLTexture::upload(image);
    if (!texture) {
        return nullptr;
    }
    texture->setFilter(GL_LINEAR);
    texture->setWrapMode(GL_CLAMP_TO_EDGE);

    if (m_textureCache.size() >= kMaxCachedTextures) {
        m_textureCache.erase(m_textureCache.begin());
    }
    GLTexture *raw = texture.get();
    m_textureCache.push_back(CachedTexture{
        .key = key,
        .size = size,
        .texture = std::move(texture),
    });
    qCDebug(TRAIL) << "cursor image uploaded to cache (" << m_textureCache.size() << "entries):"
                   << image.size() << "hotspot" << m_cursorShape.hotspot;
    return raw;
}

bool TrailEffect::renderCursorItemToTexture(const Cursor *cursor, RenderView *view, double scale)
{
    if (!cursor || !view) {
        return false;
    }
    WorkspaceScene *scene = effects->scene();
    Item *cursorItem = scene ? scene->cursorItem() : nullptr;
    ItemRenderer *renderer = (scene && view->renderDevice()) ? scene->renderer(view->renderDevice()) : nullptr;
    if (!cursorItem || !renderer || (!m_systemCursorHidden && !cursorItem->isVisible())) {
        return false;
    }

    const RectF localBounds = cursorItem->boundingRect();
    if (localBounds.isEmpty()) {
        return false;
    }
    const RectF sceneBounds = cursorItem->mapToScene(localBounds);
    const QSize pixelSize(std::max(1, int(std::ceil(sceneBounds.width() * scale))),
                          std::max(1, int(std::ceil(sceneBounds.height() * scale))));
    if (pixelSize.width() > kMaxSurfaceCursorSize || pixelSize.height() > kMaxSurfaceCursorSize) {
        return false;
    }

    if (!m_surfaceCursorTexture || m_surfaceCursorTexture->size() != pixelSize || !m_surfaceCursorFbo || !m_surfaceCursorFbo->valid()) {
        m_surfaceCursorFbo.reset();
        m_surfaceCursorTexture = GLTexture::allocate(GL_RGBA8, pixelSize);
        if (!m_surfaceCursorTexture) {
            return false;
        }
        m_surfaceCursorTexture->setFilter(GL_LINEAR);
        m_surfaceCursorTexture->setWrapMode(GL_CLAMP_TO_EDGE);
        m_surfaceCursorFbo = std::make_unique<GLFramebuffer>(m_surfaceCursorTexture.get());
        if (!m_surfaceCursorFbo->valid()) {
            m_surfaceCursorFbo.reset();
            m_surfaceCursorTexture.reset();
            return false;
        }
        qCDebug(TRAIL) << "allocated GPU FBO for surface cursor:" << pixelSize << "scale" << scale;
    }

    const QSizeF logicalSize(double(pixelSize.width()) / scale, double(pixelSize.height()) / scale);
    const RectF renderRect(sceneBounds.topLeft(), logicalSize);
    const RenderTarget target(m_surfaceCursorFbo.get(), ColorDescription::sRGB);
    const RenderViewport targetViewport(renderRect, scale, target, QPoint());

    const GLboolean scissorWasEnabled = glIsEnabled(GL_SCISSOR_TEST);
    if (scissorWasEnabled) {
        glDisable(GL_SCISSOR_TEST);
    }

    if (!cursorItem->isVisible()) {
        preprocessItemTree(cursorItem, renderer);
    }

    GLFramebuffer::pushFramebuffer(m_surfaceCursorFbo.get());
    renderer->beginFrame(target, targetViewport);
    glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    const bool ok = renderer->renderItem(target, targetViewport, cursorItem, 0, Region::infinite(), WindowPaintData(), {}, {});
    renderer->endFrame();
    GLFramebuffer::popFramebuffer();

    if (scissorWasEnabled) {
        glEnable(GL_SCISSOR_TEST);
    }

    if (!ok) {
        return false;
    }

    m_cursorShape.size = logicalSize;
    m_cursorShape.hotspot = cursorItem->position() - sceneBounds.topLeft();
    m_activeCursorTexture = m_surfaceCursorTexture.get();
    return true;
}

void TrailEffect::refreshCursorShape(RenderView *view, double targetScale)
{
    const Cursor *cursor = Cursors::self()->currentCursor();
    const CursorSource *source = cursor ? cursor->source() : nullptr;
    m_cursorImageState = CursorImageState{
        .source = source,
        .size = cursor ? cursor->rect().size() : QSizeF(),
        .hotspot = cursor ? cursor->hotspot() : QPointF(),
        .surfaceScale = targetScale,
    };

    if (!cursor || !source || source->isBlank()) {
        m_activeCursorTexture = nullptr;
        m_cursorShape = Trail::CursorShape();
        return;
    }

    if (const auto *shapeSource = qobject_cast<const ShapeCursorSource *>(source)) {
        const QImage image = shapeSource->image();
        if (image.isNull()) {
            m_activeCursorTexture = nullptr;
            m_cursorShape = Trail::CursorShape();
            return;
        }
        const qreal dpr = image.devicePixelRatio() > 0.0 ? image.devicePixelRatio() : 1.0;
        m_cursorShape.size = QSizeF(image.size()) / dpr;
        m_cursorShape.hotspot = shapeSource->hotspot();
        m_activeCursorTexture = getOrUploadCachedTexture(image);
        return;
    }

    if (qobject_cast<const SurfaceCursorSource *>(source)) {
        if (renderCursorItemToTexture(cursor, view, targetScale)) {
            return;
        }
    }

    const PlatformCursorImage cursorImage = effects->cursorImage();
    const QImage image = cursorImage.image();
    if (image.isNull()) {
        m_activeCursorTexture = nullptr;
        m_cursorShape = Trail::CursorShape();
        return;
    }

    const qreal dpr = image.devicePixelRatio() > 0.0 ? image.devicePixelRatio() : 1.0;
    m_cursorShape.size = QSizeF(image.size()) / dpr;
    m_cursorShape.hotspot = cursorImage.hotSpot();
    m_activeCursorTexture = getOrUploadCachedTexture(image);
}

bool TrailEffect::anyFeatureEnabled() const noexcept
{
    return m_enabled && (m_arrayRenderer.isEnabled() || m_motionBlurRenderer.isEnabled());
}

bool TrailEffect::canDraw() const
{
    return anyFeatureEnabled() && m_activeCursorTexture && m_cursorShape.isValid();
}

bool TrailEffect::isOutputRenderPass(LogicalOutput *screen) const
{
    if (!m_currentView || !screen) {
        return false;
    }
    BackendOutput *const viewOutput = m_currentView->backendOutput();
    return viewOutput && viewOutput == screen->backendOutput();
}

bool TrailEffect::isActive() const
{
    if (m_systemCursorHidden) {
        return true;
    }
    for (const OutputEntry &entry : m_frames) {
        const OutputFrameState &frame = *entry.state;
        if (!frame.previousDamage.isEmpty() || !frame.damage.isEmpty()) {
            return true;
        }
        if (anyFeatureEnabled() && !frame.ring.empty()) {
            return true;
        }
    }
    for (const std::unique_ptr<CaptureViewState> &capture : m_captureViews) {
        if (!capture->previousDamage.isEmpty() || !capture->damage.isEmpty()) {
            return true;
        }
    }
    return false;
}

bool TrailEffect::blocksDirectScanout() const
{
    return anyFeatureEnabled() && (m_blockDirectScanout || m_systemCursorHidden) && m_scanoutBlockOutput;
}

int TrailEffect::requestedEffectChainPosition() const
{
    return 0;
}

void TrailEffect::reportFrameStats(std::size_t cursorCount)
{
    ++m_statsFrames;
    m_statsCursors += cursorCount;

    const Trail::TimeUs now = monotonicNowUs();
    if (m_statsSince == 0) {
        m_statsSince = now;
        return;
    }
    if (now - m_statsSince < kStatsIntervalUs) {
        return;
    }

    std::uint64_t dropped = 0;
    for (const OutputEntry &entry : m_frames) {
        dropped += entry.state->ring.droppedSamples();
    }

    const double seconds = double(now - m_statsSince) / 1'000'000.0;
    qCDebug(TRAIL) << "trail stats:"
                   << double(m_statsCursors) / seconds << "cursors/s,"
                   << double(m_statsFrames) / seconds << "frames/s,"
                   << double(m_statsCursors) / std::max<std::uint64_t>(1, m_statsFrames) << "cursors/frame,"
                   << dropped << "dropped in total";

    m_statsSince = now;
    m_statsFrames = 0;
    m_statsCursors = 0;
}

} // namespace KWin
