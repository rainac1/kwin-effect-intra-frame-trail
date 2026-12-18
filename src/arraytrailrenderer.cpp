#include "arraytrailrenderer.h"

#include <kwin/core/colorspace.h>
#include <kwin/core/rect.h>
#include <kwin/core/rendertarget.h>
#include <kwin/core/renderviewport.h>
#include <kwin/opengl/eglcontext.h>
#include <kwin/opengl/glshader.h>
#include <kwin/opengl/glshadermanager.h>
#include <kwin/opengl/gltexture.h>

#include <KConfigGroup>
#include <QLoggingCategory>
#include <QVector2D>
#include <QVector3D>
#include <QVector4D>

#include <algorithm>
#include <cmath>

Q_DECLARE_LOGGING_CATEGORY(TRAIL)

namespace KWin
{

namespace
{

constexpr bool kDefaultArrayEnabled = false;
constexpr int kDefaultMaxSamples = 256;
constexpr int kMaxSampleLimit = 1024;
constexpr bool kDefaultFadeEnabled = true;
constexpr double kDefaultFadeBase = 1.618;
constexpr double kMinFadeBase = 1.0;
constexpr double kMaxFadeBase = 16.0;
constexpr float kHeadMatchEpsilon = 0.01f;

Rect toIntRect(const QRectF &rect)
{
    return RectF(rect).toAlignedRect();
}

bool isSameLogicalPoint(const Trail::Sample &sample, const QPointF &pos)
{
    return std::abs(sample.x - float(pos.x())) < kHeadMatchEpsilon
        && std::abs(sample.y - float(pos.y())) < kHeadMatchEpsilon;
}

Trail::FadeMode parseFadeMode(const QString &value)
{
    const QString normalized = value.trimmed().toLower();
    if (normalized.isEmpty() || normalized == QLatin1String("geometric")) {
        return Trail::FadeMode::Geometric;
    }
    qCWarning(TRAIL) << "unknown FadeMode" << value << "; falling back to geometric";
    return Trail::FadeMode::Geometric;
}

} // namespace

ArrayTrailRenderer::ArrayTrailRenderer()
{
    m_vertices3D.reserve(std::size_t(kDefaultMaxSamples) * 6);
    m_vertices2D.reserve(std::size_t(kDefaultMaxSamples) * 6);
    m_levelOpacities = Trail::buildLevelOpacities(m_fade);
}

ArrayTrailRenderer::~ArrayTrailRenderer() = default;

void ArrayTrailRenderer::configure(const KConfigGroup &config)
{
    m_enabled = config.readEntry("ArrayEnabled", kDefaultArrayEnabled);
    m_maxSamples = std::clamp(config.readEntry("MaxSamples", kDefaultMaxSamples), 1, kMaxSampleLimit);

    m_fade.enabled = config.readEntry("Fade", kDefaultFadeEnabled);
    m_fade.mode = parseFadeMode(config.readEntry("FadeMode", QStringLiteral("geometric")));
    m_fade.base = std::clamp(config.readEntry("FadeBase", kDefaultFadeBase), kMinFadeBase, kMaxFadeBase);
    m_levelOpacities = Trail::buildLevelOpacities(m_fade);
}

Region ArrayTrailRenderer::prepareFrame(ViewState &state, const Trail::FrameInput &input) const
{
    state.samples.clear();
    state.damage = Region();
    state.headIncluded = false;
    state.hasTrail = false;

    if (!m_enabled || !input.cursorShape.isValid()) {
        return state.damage;
    }

    const Rect viewBounds = toIntRect(input.viewBounds);

    if (!input.hideSystemCursor) {
        if (input.rawSamples.empty()) {
            return state.damage;
        }

        const std::size_t total = input.rawSamples.size();
        const std::size_t maxCount = std::size_t(m_maxSamples);
        const std::size_t startIdx = (total > maxCount) ? (total - maxCount) : 0;

        state.samples.reserve(total - startIdx);

        for (std::size_t i = startIdx; i < total; ++i) {
            const Trail::Sample &sample = input.rawSamples[i];
            if (input.hasHead && isSameLogicalPoint(sample, input.headPos)) {
                continue;
            }
            const Rect rect = toIntRect(Trail::cursorRect(sample, input.cursorShape));
            if (!viewBounds.intersects(rect)) {
                continue;
            }
            state.samples.push_back(sample);
            state.damage += rect;
        }

        state.hasTrail = !state.samples.empty();
        return state.damage;
    }

    if (!input.hasHead) {
        return state.damage;
    }

    const Trail::Sample headSample{
        .x = float(input.headPos.x()),
        .y = float(input.headPos.y()),
        .time = input.frameTimeUs,
        .warp = false,
    };
    const Rect headRect = toIntRect(Trail::cursorRect(headSample, input.cursorShape));
    const bool headVisible = viewBounds.intersects(headRect);

    const std::size_t maxCount = std::size_t(m_maxSamples);
    // Reserve one slot for the head cursor when it lies inside this view so it
    // is never evicted by the MaxSamples budget.
    const std::size_t trailBudget = headVisible ? (maxCount > 0 ? maxCount - 1 : 0) : maxCount;

    if (trailBudget > 0 && !input.rawSamples.empty()) {
        const std::size_t total = input.rawSamples.size();
        std::size_t trailingCount = 0;
        std::size_t firstIdx = total;
        for (std::size_t i = total; i > 0 && trailingCount < trailBudget; --i) {
            const Trail::Sample &sample = input.rawSamples[i - 1];
            if (isSameLogicalPoint(sample, input.headPos)) {
                continue;
            }
            const Rect rect = toIntRect(Trail::cursorRect(sample, input.cursorShape));
            if (!viewBounds.intersects(rect)) {
                continue;
            }
            firstIdx = i - 1;
            ++trailingCount;
        }

        state.samples.reserve(trailingCount + (headVisible ? 1 : 0));
        for (std::size_t i = firstIdx; i < total; ++i) {
            const Trail::Sample &sample = input.rawSamples[i];
            if (isSameLogicalPoint(sample, input.headPos)) {
                continue;
            }
            const Rect rect = toIntRect(Trail::cursorRect(sample, input.cursorShape));
            if (!viewBounds.intersects(rect)) {
                continue;
            }
            state.samples.push_back(sample);
            state.damage += rect;
        }
        state.hasTrail = !state.samples.empty();
    }

    if (headVisible) {
        state.samples.push_back(headSample);
        state.damage += headRect;
        state.headIncluded = true;
    }

    return state.damage;
}

void ArrayTrailRenderer::clearFrame(ViewState &state) const
{
    state.samples.clear();
    state.damage = Region();
    state.headIncluded = false;
    state.hasTrail = false;
}

void ArrayTrailRenderer::cleanupGL()
{
    m_trailShader.reset();
    m_trailShaderAttempted = false;
    m_locTextureMatrix = -1;
    m_locCursorOrigin = -1;
    m_locCursorInvSize = -1;
    m_locMaskCursor = -1;
}

void ArrayTrailRenderer::paint(const TrailRenderContext &ctx, const ViewState &state)
{
    if (!m_enabled || state.samples.empty() || !ctx.cursorTexture || !ctx.cursorShape.isValid()) {
        return;
    }

    const double scale = ctx.viewport.scale();
    const QSizeF deviceSize = ctx.cursorShape.size * scale;
    if (deviceSize.isEmpty()) {
        return;
    }
    const QPointF deviceHotspot = ctx.cursorShape.hotspot * scale;
    const QMatrix4x4 projection = ctx.viewport.projectionMatrix();

    const GLboolean blendWasEnabled = glIsEnabled(GL_BLEND);
    GLint previousSource = GL_ONE;
    GLint previousDestination = GL_ONE_MINUS_SRC_ALPHA;
    glGetIntegerv(GL_BLEND_SRC_RGB, &previousSource);
    glGetIntegerv(GL_BLEND_DST_RGB, &previousDestination);

    glEnable(GL_BLEND);
    // Cursor textures are premultiplied RGBA, matching KWin's scene renderer.
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);

    if (ensureShader()) {
        const QMatrix4x4 texMatrix = ctx.cursorTexture->matrix(NormalizedCoordinates);
        const QVector2D uvTL = (texMatrix * QVector4D(0.0f, 0.0f, 0.0f, 1.0f)).toVector2D();
        const QVector2D uvTR = (texMatrix * QVector4D(1.0f, 0.0f, 0.0f, 1.0f)).toVector2D();
        const QVector2D uvBR = (texMatrix * QVector4D(1.0f, 1.0f, 0.0f, 1.0f)).toVector2D();
        const QVector2D uvBL = (texMatrix * QVector4D(0.0f, 1.0f, 0.0f, 1.0f)).toVector2D();

        const float width = float(deviceSize.width());
        const float height = float(deviceSize.height());

        const std::size_t sampleCount = state.samples.size();
        // When the head cursor is not part of state.samples (either drawn by
        // KWin or currently on another output), it still occupies k = 0 so the
        // trail samples ordered newest-to-oldest take k = 1 .. n - 1. When
        // state.headIncluded is true, the head is the last entry and naturally
        // receives k = 0 (opacity 1.0).
        const std::size_t headOffset = (!state.headIncluded && ctx.hasHead) ? 1 : 0;
        const std::size_t totalCursors = sampleCount + headOffset;

        m_vertices3D.clear();
        m_vertices3D.reserve(sampleCount * 6);
        for (std::size_t i = 0; i < sampleCount; ++i) {
            const Trail::Sample &sample = state.samples[i];
            const std::size_t k = (sampleCount - 1 - i) + headOffset;
            const float x0 = float(sample.x * scale - deviceHotspot.x());
            const float y0 = float(sample.y * scale - deviceHotspot.y());
            const float x1 = x0 + width;
            const float y1 = y0 + height;
            const float alpha = Trail::fractalSampleOpacity(k, totalCursors, m_levelOpacities);

            const GLVertex3D tl{QVector3D(x0, y0, alpha), uvTL};
            const GLVertex3D tr{QVector3D(x1, y0, alpha), uvTR};
            const GLVertex3D br{QVector3D(x1, y1, alpha), uvBR};
            const GLVertex3D bl{QVector3D(x0, y1, alpha), uvBL};

            m_vertices3D.push_back(tl);
            m_vertices3D.push_back(tr);
            m_vertices3D.push_back(br);
            m_vertices3D.push_back(tl);
            m_vertices3D.push_back(br);
            m_vertices3D.push_back(bl);
        }

        ShaderBinder shader(m_trailShader.get());
        m_trailShader->setUniform(GLShader::Mat4Uniform::ModelViewProjectionMatrix, projection);
        m_trailShader->setUniform(GLShader::IntUniform::Sampler, 0);
        m_trailShader->setColorspaceUniforms(ColorDescription::sRGB, ctx.renderTarget.colorDescription(), RenderingIntent::Perceptual);

        if (m_locTextureMatrix >= 0) {
            m_trailShader->setUniform(m_locTextureMatrix, texMatrix);
        }
        const bool maskCursor = !ctx.hideSystemCursor && ctx.hasHead && width > 0.0f && height > 0.0f;
        if (m_locMaskCursor >= 0) {
            m_trailShader->setUniform(m_locMaskCursor, maskCursor ? 1 : 0);
        }
        if (maskCursor) {
            const QVector2D headOrigin(float(ctx.headPos.x() * scale - deviceHotspot.x()),
                                       float(ctx.headPos.y() * scale - deviceHotspot.y()));
            const QVector2D invSize(1.0f / width, 1.0f / height);
            if (m_locCursorOrigin >= 0) {
                m_trailShader->setUniform(m_locCursorOrigin, headOrigin);
            }
            if (m_locCursorInvSize >= 0) {
                m_trailShader->setUniform(m_locCursorInvSize, invSize);
            }
        }

        ctx.cursorTexture->bind();
        GLVertexBuffer *vbo = GLVertexBuffer::streamingBuffer();
        vbo->reset();
        vbo->setVertices(m_vertices3D);
        vbo->render(GL_TRIANGLES);
        ctx.cursorTexture->unbind();
    } else {
        paintFallback(ctx, projection, state, scale, deviceSize, deviceHotspot);
    }

    glBlendFunc(previousSource, previousDestination);
    if (!blendWasEnabled) {
        glDisable(GL_BLEND);
    }
}

void ArrayTrailRenderer::paintFallback(const TrailRenderContext &ctx,
                                       const QMatrix4x4 &projection,
                                       const ViewState &state,
                                       double scale,
                                       const QSizeF &deviceSize,
                                       const QPointF &deviceHotspot)
{
    const std::vector<Trail::Sample> &samples = state.samples;
    if (!m_fade.enabled) {
        const QMatrix4x4 texMatrix = ctx.cursorTexture->matrix(NormalizedCoordinates);
        const QVector2D uvTL = (texMatrix * QVector4D(0.0f, 0.0f, 0.0f, 1.0f)).toVector2D();
        const QVector2D uvTR = (texMatrix * QVector4D(1.0f, 0.0f, 0.0f, 1.0f)).toVector2D();
        const QVector2D uvBR = (texMatrix * QVector4D(1.0f, 1.0f, 0.0f, 1.0f)).toVector2D();
        const QVector2D uvBL = (texMatrix * QVector4D(0.0f, 1.0f, 0.0f, 1.0f)).toVector2D();

        const float width = float(deviceSize.width());
        const float height = float(deviceSize.height());

        m_vertices2D.clear();
        m_vertices2D.reserve(samples.size() * 6);
        for (const Trail::Sample &sample : samples) {
            const float x0 = float(sample.x * scale - deviceHotspot.x());
            const float y0 = float(sample.y * scale - deviceHotspot.y());
            const float x1 = x0 + width;
            const float y1 = y0 + height;

            const GLVertex2D tl{QVector2D(x0, y0), uvTL};
            const GLVertex2D tr{QVector2D(x1, y0), uvTR};
            const GLVertex2D br{QVector2D(x1, y1), uvBR};
            const GLVertex2D bl{QVector2D(x0, y1), uvBL};

            m_vertices2D.push_back(tl);
            m_vertices2D.push_back(tr);
            m_vertices2D.push_back(br);
            m_vertices2D.push_back(tl);
            m_vertices2D.push_back(br);
            m_vertices2D.push_back(bl);
        }

        ShaderBinder shader(ShaderTrait::MapTexture | ShaderTrait::TransformColorspace);
        shader.shader()->setUniform(GLShader::Mat4Uniform::ModelViewProjectionMatrix, projection);
        shader.shader()->setColorspaceUniforms(ColorDescription::sRGB, ctx.renderTarget.colorDescription(), RenderingIntent::Perceptual);

        ctx.cursorTexture->bind();
        GLVertexBuffer *vbo = GLVertexBuffer::streamingBuffer();
        vbo->reset();
        vbo->setVertices(m_vertices2D);
        vbo->render(GL_TRIANGLES);
        ctx.cursorTexture->unbind();
        return;
    }

    ShaderBinder shader(ShaderTrait::MapTexture | ShaderTrait::Modulate | ShaderTrait::TransformColorspace);
    shader.shader()->setColorspaceUniforms(ColorDescription::sRGB, ctx.renderTarget.colorDescription(), RenderingIntent::Perceptual);
    const std::size_t sampleCount = samples.size();
    const std::size_t headOffset = (!state.headIncluded && ctx.hasHead) ? 1 : 0;
    const std::size_t totalCursors = sampleCount + headOffset;
    for (std::size_t i = 0; i < sampleCount; ++i) {
        const Trail::Sample &sample = samples[i];
        const std::size_t k = (sampleCount - 1 - i) + headOffset;
        const float alpha = Trail::fractalSampleOpacity(k, totalCursors, m_levelOpacities);
        QMatrix4x4 mvp = projection;
        mvp.translate(float(sample.x * scale - deviceHotspot.x()),
                      float(sample.y * scale - deviceHotspot.y()));
        shader.shader()->setUniform(GLShader::Mat4Uniform::ModelViewProjectionMatrix, mvp);
        shader.shader()->setUniform(GLShader::Vec4Uniform::ModulationConstant, QVector4D(alpha, alpha, alpha, alpha));
        ctx.cursorTexture->render(Region::infinite(), deviceSize, false);
    }
}

bool ArrayTrailRenderer::ensureShader()
{
    if (m_trailShader) {
        return true;
    }
    if (m_trailShaderAttempted) {
        return false;
    }
    m_trailShaderAttempted = true;

    const EglContext *ctx = EglContext::currentContext();
    const bool isGLES = ctx && ctx->openglVersionString().startsWith("OpenGL ES");

    const QByteArray header = isGLES
        ? QByteArrayLiteral("#version 300 es\nprecision highp float;\n")
        : QByteArrayLiteral("#version 140\n");

    const QByteArray vertexSource = header + QByteArrayLiteral(R"(
in vec3 position;
in vec2 texcoord;

uniform mat4 modelViewProjectionMatrix;

out vec2 texcoord0;
out vec2 v_devicePos;
out float v_alpha;

void main()
{
    texcoord0 = texcoord;
    v_devicePos = position.xy;
    v_alpha = position.z;
    gl_Position = modelViewProjectionMatrix * vec4(position.xy, 0.0, 1.0);
}
)");

    const QByteArray fragmentSource = header + QByteArrayLiteral(R"(
#include "colormanagement.glsl"

uniform sampler2D sampler;
uniform mat4 u_textureMatrix;
uniform vec2 u_cursorOrigin;
uniform vec2 u_cursorInvSize;
uniform int u_maskCursor;

in vec2 texcoord0;
in vec2 v_devicePos;
in float v_alpha;

out vec4 fragColor;

void main()
{
    vec4 color = texture(sampler, texcoord0);
    if (color.a <= 0.0) {
        discard;
    }

    float mask = v_alpha;
    if (u_maskCursor != 0) {
        vec2 headUv = (v_devicePos - u_cursorOrigin) * u_cursorInvSize;
        if (headUv.x >= 0.0 && headUv.x <= 1.0 && headUv.y >= 0.0 && headUv.y <= 1.0) {
            vec2 mappedHeadUv = (u_textureMatrix * vec4(headUv, 0.0, 1.0)).xy;
            mask *= (1.0 - texture(sampler, mappedHeadUv).a);
        }
    }
    if (mask <= 0.0) {
        discard;
    }

    color = sourceEncodingToNitsInDestinationColorspace(color);
    color = nitsToDestinationEncoding(color);
    fragColor = color * mask;
}
)");

    m_trailShader = ShaderManager::instance()->loadShaderFromCode(vertexSource, fragmentSource);
    if (!m_trailShader) {
        qCWarning(TRAIL) << "failed to compile custom batched array trail shader; falling back to built-in KWin shader";
        return false;
    }

    m_locTextureMatrix = m_trailShader->uniformLocation("u_textureMatrix");
    m_locCursorOrigin = m_trailShader->uniformLocation("u_cursorOrigin");
    m_locCursorInvSize = m_trailShader->uniformLocation("u_cursorInvSize");
    m_locMaskCursor = m_trailShader->uniformLocation("u_maskCursor");
    qCDebug(TRAIL) << "compiled custom batched array trail shader (GLES:" << isGLES << ")";
    return true;
}

} // namespace KWin
