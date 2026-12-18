#pragma once

#include "arraytrailmath.h"
#include "trailrenderer.h"

#include <kwin/core/region.h>
#include <kwin/opengl/glvertexbuffer.h>

#include <QMatrix4x4>
#include <QPointF>
#include <QSizeF>

#include <memory>
#include <vector>

class KConfigGroup;

namespace KWin
{

class GLShader;

/**
 * Independent renderer for the discrete intra-frame cursor array trail.
 *
 * Completely decoupled from the motion blur renderer: owns its own
 * configuration, per-view prepared samples/damage, batched GLSL shader, and
 * fallback path.
 */
class ArrayTrailRenderer
{
public:
    struct ViewState
    {
        std::vector<Trail::Sample> samples;
        Region damage;
        /** True when the newest sample in @c samples is the head cursor itself. */
        bool headIncluded = false;
        /** True when @c samples contains trailing samples that require an erasing frame. */
        bool hasTrail = false;
    };

    ArrayTrailRenderer();
    ~ArrayTrailRenderer();

    void configure(const KConfigGroup &config);

    bool isEnabled() const noexcept
    {
        return m_enabled;
    }

    Region prepareFrame(ViewState &state, const Trail::FrameInput &input) const;
    void clearFrame(ViewState &state) const;

    void paint(const TrailRenderContext &ctx, const ViewState &state);
    void cleanupGL();

private:
    bool ensureShader();
    void paintFallback(const TrailRenderContext &ctx,
                       const QMatrix4x4 &projection,
                       const ViewState &state,
                       double scale,
                       const QSizeF &deviceSize,
                       const QPointF &deviceHotspot);

    std::unique_ptr<GLShader> m_trailShader;
    bool m_trailShaderAttempted = false;
    int m_locTextureMatrix = -1;
    int m_locCursorOrigin = -1;
    int m_locCursorInvSize = -1;
    int m_locMaskCursor = -1;

    std::vector<GLVertex3D> m_vertices3D;
    std::vector<GLVertex2D> m_vertices2D;

    bool m_enabled = false;
    int m_maxSamples = 256;
    Trail::FractalOpacityConfig m_fade;
    Trail::LevelOpacityTable m_levelOpacities{};
};

} // namespace KWin
