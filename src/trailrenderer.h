#pragma once

#include "trailsample.h"

#include <QPointF>
#include <QRectF>

#include <span>

namespace Trail
{

/**
 * Per-frame motion snapshot shared between independent trail renderers.
 *
 * Free of any KWin or OpenGL dependency so individual trail math modules can
 * consume it directly in unit tests.
 */
struct FrameInput
{
    /** All samples collected for this frame, ordered oldest first. */
    std::span<const Sample> rawSamples;
    CursorShape cursorShape;
    bool hasHead = false;
    QPointF headPos;
    /**
     * True when the effect is hiding the system cursor so each renderer
     * performs its own complete render (array renders the head cursor; motion
     * blur renders the full unmasked streak and converges to a crisp cursor
     * when stationary) instead of masking out a real cursor on top.
     */
    bool hideSystemCursor = false;
    TimeUs frameTimeUs = 0;
    TimeUs frameIntervalUs = 0;
    /** Logical bounds of the target output or capture view. */
    QRectF viewBounds;
};

} // namespace Trail

namespace KWin
{

class GLTexture;
class RenderTarget;
class RenderViewport;

/**
 * Per-pass OpenGL context handed to each independent trail renderer during
 * TrailEffect::paintScreen().
 */
struct TrailRenderContext
{
    const RenderTarget &renderTarget;
    const RenderViewport &viewport;
    GLTexture *cursorTexture = nullptr;
    const Trail::CursorShape &cursorShape;
    bool hasHead = false;
    QPointF headPos;
    bool hideSystemCursor = false;
};

} // namespace KWin
