#pragma once

#include "trailrenderer.h"

#include <QPointF>
#include <QRectF>

#include <cstddef>
#include <vector>

/**
 * Pure trajectory and swept-geometry math for the 1-frame cursor motion blur
 * trail. Deliberately free of any KWin or OpenGL dependency so it can be unit
 * tested without a compositor.
 */
namespace Trail
{

/** Maximum polyline vertices uploaded to the motion blur shader (63 segments). */
inline constexpr std::size_t kMaxMotionBlurPoints = 64;

/** Minimum total logical displacement (px) required to render a motion blur trail. */
inline constexpr float kMinMotionBlurDistancePx = 0.5f;

/**
 * A vertex along the 1-frame cursor polyline in logical coordinates.
 *
 * cumulativeWeight is monotonically non-decreasing from 0.0 at index 0 to 1.0
 * at the final vertex, so segment j = [j, j + 1] carries exact time weight
 * (points[j + 1].cumulativeWeight - points[j].cumulativeWeight).
 */
struct MotionBlurPoint
{
    float x = 0.0f;
    float y = 0.0f;
    float cumulativeWeight = 0.0f;
};

/**
 * Persistent cross-frame anchor stored per output / per capture view so that
 * adjacent frames stitch seamlessly head-to-tail.
 */
struct MotionBlurAnchor
{
    bool valid = false;
    bool movedLastFrame = false;
    QPointF pos;
    TimeUs time = 0;
};

/** Prepared 1-frame cursor motion trajectory in logical coordinates. */
struct MotionBlurPath
{
    std::vector<MotionBlurPoint> points;
    QRectF sweptBounds;
    /**
     * True when the path has converged to a stationary cursor at headPos
     * (zero displacement while HideSystemCursor is active) rather than a
     * motion blur streak that requires a follow-up erasing frame.
     */
    bool stationary = false;

    bool isValid() const noexcept
    {
        return points.size() >= 2;
    }
};

/** Logical rectangle swept by the cursor moving linearly from @p a to @p b. */
QRectF segmentSweptRect(const MotionBlurPoint &a, const MotionBlurPoint &b, const CursorShape &shape);

/**
 * Build the 1-frame motion blur polyline for the current frame and advance
 * @p anchor for the next frame.
 *
 * - Connects seamlessly from the previous frame's end anchor through all
 *   intra-frame samples to the current cursor head position.
 * - Breaks the path across pointer warps (Sample::warp).
 * - Synthesizes a natural initial step when starting from rest so the resting
 *   position does not produce a bright stationary ghost.
 * - Simplifies high-polling-rate paths above kMaxMotionBlurPoints via
 *   Ramer-Douglas-Peucker while preserving exact endpoints and timestamps.
 */
MotionBlurPath buildMotionBlurPath(MotionBlurAnchor &anchor, const FrameInput &input);

} // namespace Trail
