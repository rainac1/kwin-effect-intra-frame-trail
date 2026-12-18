#include "motionblurmath.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace Trail
{

namespace
{

struct RawVertex
{
    float x = 0.0f;
    float y = 0.0f;
    TimeUs time = 0;
};

constexpr float kDuplicateEpsilon = 1e-3f;
constexpr float kHeadAppendEpsilon = 0.01f;
constexpr TimeUs kMinSyntheticStepUs = 125;
constexpr float kInitialRdpTolerancePx = 0.25f;

float distanceBetween(float ax, float ay, float bx, float by) noexcept
{
    return std::hypot(bx - ax, by - ay);
}

float pointToSegmentDistance(const RawVertex &p, const RawVertex &a, const RawVertex &b) noexcept
{
    const float dx = b.x - a.x;
    const float dy = b.y - a.y;
    const float lenSq = dx * dx + dy * dy;
    if (lenSq <= 1e-8f) {
        return distanceBetween(p.x, p.y, a.x, a.y);
    }
    const float t = std::clamp(((p.x - a.x) * dx + (p.y - a.y) * dy) / lenSq, 0.0f, 1.0f);
    const float projX = a.x + t * dx;
    const float projY = a.y + t * dy;
    return distanceBetween(p.x, p.y, projX, projY);
}

void rdpMark(const std::vector<RawVertex> &verts,
             std::size_t first,
             std::size_t last,
             float tolerance,
             std::vector<std::uint8_t> &keep)
{
    if (last <= first + 1) {
        return;
    }

    float maxDist = -1.0f;
    std::size_t split = first;
    for (std::size_t i = first + 1; i < last; ++i) {
        const float d = pointToSegmentDistance(verts[i], verts[first], verts[last]);
        if (d > maxDist) {
            maxDist = d;
            split = i;
        }
    }

    if (maxDist > tolerance && split > first && split < last) {
        keep[split] = 1;
        rdpMark(verts, first, split, tolerance, keep);
        rdpMark(verts, split, last, tolerance, keep);
    }
}

std::vector<RawVertex> simplifyPolyline(const std::vector<RawVertex> &verts, std::size_t maxPoints)
{
    if (verts.size() <= maxPoints) {
        return verts;
    }

    std::vector<std::uint8_t> keep(verts.size(), 0);
    float tolerance = kInitialRdpTolerancePx;
    std::vector<RawVertex> reduced;
    reduced.reserve(maxPoints);

    for (int iter = 0; iter < 16; ++iter) {
        std::fill(keep.begin(), keep.end(), 0);
        keep.front() = 1;
        keep.back() = 1;
        rdpMark(verts, 0, verts.size() - 1, tolerance, keep);

        reduced.clear();
        for (std::size_t i = 0; i < verts.size(); ++i) {
            if (keep[i]) {
                reduced.push_back(verts[i]);
            }
        }
        if (reduced.size() <= maxPoints) {
            return reduced;
        }
        tolerance *= 2.0f;
    }

    // Hard guarantee: uniformly thin the last reduced result while preserving endpoints.
    std::vector<RawVertex> capped;
    capped.reserve(maxPoints);
    capped.push_back(verts.front());
    const std::size_t interior = maxPoints - 2;
    for (std::size_t i = 1; i <= interior; ++i) {
        const std::size_t idx = (i * (verts.size() - 1)) / (maxPoints - 1);
        capped.push_back(verts[idx]);
    }
    capped.push_back(verts.back());
    return capped;
}

MotionBlurPath makeStationaryPath(const QPointF &headPos, const CursorShape &shape)
{
    const float x = float(headPos.x());
    const float y = float(headPos.y());
    MotionBlurPath path;
    path.points = {
        MotionBlurPoint{.x = x, .y = y, .cumulativeWeight = 0.0f},
        MotionBlurPoint{.x = x, .y = y, .cumulativeWeight = 1.0f},
    };
    path.sweptBounds = segmentSweptRect(path.points[0], path.points[1], shape);
    path.stationary = true;
    return path;
}

} // namespace

QRectF segmentSweptRect(const MotionBlurPoint &a, const MotionBlurPoint &b, const CursorShape &shape)
{
    const Sample sa{.x = a.x, .y = a.y, .time = 0, .warp = false};
    const Sample sb{.x = b.x, .y = b.y, .time = 0, .warp = false};
    return cursorRect(sa, shape).united(cursorRect(sb, shape));
}

MotionBlurPath buildMotionBlurPath(MotionBlurAnchor &anchor, const FrameInput &input)
{
    MotionBlurPath path;

    if (!input.hasHead || !input.cursorShape.isValid()) {
        anchor = MotionBlurAnchor{};
        return path;
    }

    if (input.rawSamples.empty()) {
        anchor.valid = true;
        anchor.movedLastFrame = false;
        anchor.pos = input.headPos;
        anchor.time = input.frameTimeUs;
        if (input.hideSystemCursor) {
            return makeStationaryPath(input.headPos, input.cursorShape);
        }
        return path;
    }

    // Break the path across any pointer warp inside this frame's samples.
    bool sawWarp = false;
    std::size_t sampleStart = 0;
    for (std::size_t i = 0; i < input.rawSamples.size(); ++i) {
        if (input.rawSamples[i].warp) {
            sawWarp = true;
            sampleStart = i;
        }
    }

    std::vector<RawVertex> rawVerts;
    rawVerts.reserve((input.rawSamples.size() - sampleStart) + 2);

    const TimeUs frameIntervalUs = std::max<TimeUs>(input.frameIntervalUs, kMinSyntheticStepUs);

    if (!sawWarp && anchor.valid) {
        const Sample &firstSample = input.rawSamples[sampleStart];
        const bool continuous = anchor.movedLastFrame
            && firstSample.time >= anchor.time
            && (firstSample.time - anchor.time) <= std::max<TimeUs>(frameIntervalUs * 2, 1000);

        TimeUs tStart = anchor.time;
        if (!continuous) {
            const std::size_t postWarpCount = input.rawSamples.size() - sampleStart;
            const TimeUs lastTime = input.rawSamples.back().time;
            TimeUs stepUs = frameIntervalUs / std::max<TimeUs>(1, TimeUs(postWarpCount));
            if (postWarpCount >= 2 && lastTime > firstSample.time) {
                stepUs = (lastTime - firstSample.time) / TimeUs(postWarpCount - 1);
            }
            stepUs = std::clamp(stepUs, kMinSyntheticStepUs, frameIntervalUs);
            tStart = (firstSample.time > stepUs) ? (firstSample.time - stepUs) : 0;
        }

        rawVerts.push_back(RawVertex{
            .x = float(anchor.pos.x()),
            .y = float(anchor.pos.y()),
            .time = tStart,
        });
    }

    for (std::size_t i = sampleStart; i < input.rawSamples.size(); ++i) {
        const Sample &s = input.rawSamples[i];
        if (!rawVerts.empty() && distanceBetween(rawVerts.back().x, rawVerts.back().y, s.x, s.y) < kDuplicateEpsilon) {
            rawVerts.back().time = std::max(rawVerts.back().time, s.time);
            continue;
        }
        rawVerts.push_back(RawVertex{
            .x = s.x,
            .y = s.y,
            .time = s.time,
        });
    }

    const float headX = float(input.headPos.x());
    const float headY = float(input.headPos.y());
    if (rawVerts.empty()) {
        rawVerts.push_back(RawVertex{
            .x = headX,
            .y = headY,
            .time = input.frameTimeUs,
        });
    } else if (distanceBetween(rawVerts.back().x, rawVerts.back().y, headX, headY) > kHeadAppendEpsilon) {
        rawVerts.push_back(RawVertex{
            .x = headX,
            .y = headY,
            .time = std::max(rawVerts.back().time, input.frameTimeUs),
        });
    }

    // Advance persistent anchor for seamless stitching on the next frame.
    anchor.valid = true;
    anchor.pos = input.headPos;
    anchor.time = rawVerts.back().time;

    double totalLen = 0.0;
    for (std::size_t i = 0; i + 1 < rawVerts.size(); ++i) {
        totalLen += double(distanceBetween(rawVerts[i].x, rawVerts[i].y, rawVerts[i + 1].x, rawVerts[i + 1].y));
    }

    if (rawVerts.size() < 2 || totalLen < double(kMinMotionBlurDistancePx)) {
        anchor.movedLastFrame = false;
        if (input.hideSystemCursor) {
            return makeStationaryPath(input.headPos, input.cursorShape);
        }
        return path;
    }

    anchor.movedLastFrame = true;

    std::vector<RawVertex> verts = simplifyPolyline(rawVerts, kMaxMotionBlurPoints);
    if (verts.size() < 2) {
        anchor.movedLastFrame = false;
        if (input.hideSystemCursor) {
            return makeStationaryPath(input.headPos, input.cursorShape);
        }
        return path;
    }

    // Enforce monotonically non-decreasing timestamps on kept vertices.
    for (std::size_t i = 1; i < verts.size(); ++i) {
        if (verts[i].time < verts[i - 1].time) {
            verts[i].time = verts[i - 1].time;
        }
    }

    const std::size_t segCount = verts.size() - 1;
    std::vector<double> weights(segCount, 0.0);

    double sumDt = 0.0;
    std::size_t positiveDtCount = 0;
    for (std::size_t j = 0; j < segCount; ++j) {
        const double dt = double(verts[j + 1].time - verts[j].time);
        weights[j] = dt;
        if (dt > 0.0) {
            sumDt += dt;
            ++positiveDtCount;
        }
    }

    if (sumDt > 0.0) {
        const double fallbackDt = 0.5 * (sumDt / double(positiveDtCount));
        double totalWeight = 0.0;
        for (std::size_t j = 0; j < segCount; ++j) {
            if (weights[j] <= 0.0) {
                weights[j] = fallbackDt;
            }
            totalWeight += weights[j];
        }
        for (double &w : weights) {
            w /= totalWeight;
        }
    } else {
        double keptLen = 0.0;
        for (std::size_t j = 0; j < segCount; ++j) {
            weights[j] = double(distanceBetween(verts[j].x, verts[j].y, verts[j + 1].x, verts[j + 1].y));
            keptLen += weights[j];
        }
        if (keptLen > 0.0) {
            for (double &w : weights) {
                w /= keptLen;
            }
        } else {
            const double uniform = 1.0 / double(segCount);
            std::fill(weights.begin(), weights.end(), uniform);
        }
    }

    path.points.reserve(verts.size());
    double cumulative = 0.0;
    for (std::size_t i = 0; i < verts.size(); ++i) {
        float w = 0.0f;
        if (i == 0) {
            w = 0.0f;
        } else if (i + 1 == verts.size()) {
            w = 1.0f;
        } else {
            cumulative += weights[i - 1];
            w = float(std::clamp(cumulative, 0.0, 1.0));
        }
        path.points.push_back(MotionBlurPoint{
            .x = verts[i].x,
            .y = verts[i].y,
            .cumulativeWeight = w,
        });
    }

    QRectF bounds;
    for (std::size_t j = 0; j + 1 < path.points.size(); ++j) {
        const QRectF segRect = segmentSweptRect(path.points[j], path.points[j + 1], input.cursorShape);
        bounds = bounds.isEmpty() ? segRect : bounds.united(segRect);
    }
    path.sweptBounds = bounds;
    return path;
}

MotionBlurPath makeStationaryPath(const QPointF &headPos, const CursorShape &shape)
{
    const float x = float(headPos.x());
    const float y = float(headPos.y());
    MotionBlurPath path;
    path.points = {
        MotionBlurPoint{.x = x, .y = y, .cumulativeWeight = 0.0f},
        MotionBlurPoint{.x = x, .y = y, .cumulativeWeight = 1.0f},
    };
    path.sweptBounds = segmentSweptRect(path.points[0], path.points[1], shape);
    path.stationary = true;
    return path;
}

} // namespace Trail
