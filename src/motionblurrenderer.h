#pragma once

#include "motionblurmath.h"
#include "trailrenderer.h"

#include <kwin/core/region.h>

#include <QSize>
#include <epoxy/gl.h>

#include <memory>
#include <vector>

class KConfigGroup;

namespace KWin
{

class GLFramebuffer;
class GLShader;
class GLTexture;

/**
 * Independent renderer for the 1-frame cursor motion blur trail.
 *
 * Completely decoupled from the cursor array renderer: owns its own
 * configuration, per-view persistent stitching anchor, Slab-Clipped Local
 * Multi-Tap Gather shader, and reusable local background blit target for
 * true linear-space compositing.
 */
class MotionBlurRenderer
{
public:
    struct ViewState
    {
        /** Persists across frames so adjacent motion blur trails stitch head-to-tail. */
        Trail::MotionBlurAnchor anchor;
        /** Per-frame prepared polyline. */
        Trail::MotionBlurPath path;
        /** Per-frame logical damage covered by the motion blur. */
        Region damage;

        bool hasBlur() const noexcept
        {
            return path.isValid() && !damage.isEmpty();
        }

        bool hasTrail() const noexcept
        {
            return hasBlur() && !path.stationary;
        }
    };

    MotionBlurRenderer();
    ~MotionBlurRenderer();

    void configure(const KConfigGroup &config);

    bool isEnabled() const noexcept
    {
        return m_enabled && m_opacity > 0.0f;
    }

    float opacity() const noexcept
    {
        return m_opacity;
    }

    Region prepareFrame(ViewState &state, const Trail::FrameInput &input) const;
    /** Clear per-frame data while preserving the cross-frame stitching anchor. */
    void clearFrame(ViewState &state) const;
    /** Clear per-frame data AND reset the cross-frame anchor (VRR, disable, hidden cursor). */
    void resetViewState(ViewState &state) const;

    void paint(const TrailRenderContext &ctx, const ViewState &state);
    void cleanupGL();

private:
    struct BgTarget
    {
        GLenum requestedFormat = 0;
        GLenum actualFormat = 0;
        std::unique_ptr<GLTexture> texture;
        std::unique_ptr<GLFramebuffer> fbo;
    };

    bool ensureShader();
    BgTarget *ensureBgTarget(const QSize &neededSize, GLenum desiredFormat);

    std::unique_ptr<GLShader> m_blurShader;
    bool m_blurShaderAttempted = false;
    int m_locBgSampler = -1;
    int m_locHasBg = -1;
    int m_locCursorTexMatrix = -1;
    int m_locCursorSize = -1;
    int m_locCursorInvSize = -1;
    int m_locCursorHotspot = -1;
    int m_locCursorOrigin = -1;
    int m_locMaskCursor = -1;
    int m_locOpacity = -1;
    int m_locPointCount = -1;
    int m_locPoints = -1;

    /** Reusable local background copy targets keyed by requested format. */
    std::vector<BgTarget> m_bgTargets;
    GLint m_maxTexSize = 0;

    bool m_enabled = false;
    float m_opacity = 1.0f;
};

} // namespace KWin
