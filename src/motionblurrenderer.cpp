#include "motionblurrenderer.h"

#include <kwin/core/colorspace.h>
#include <kwin/core/rect.h>
#include <kwin/core/rendertarget.h>
#include <kwin/core/renderviewport.h>
#include <kwin/opengl/eglcontext.h>
#include <kwin/opengl/glframebuffer.h>
#include <kwin/opengl/glshader.h>
#include <kwin/opengl/glshadermanager.h>
#include <kwin/opengl/gltexture.h>
#include <kwin/opengl/glvertexbuffer.h>

#include <KConfigGroup>
#include <QLoggingCategory>
#include <QMatrix4x4>
#include <QVector2D>
#include <QVector4D>

#include <algorithm>
#include <array>
#include <cmath>

Q_DECLARE_LOGGING_CATEGORY(TRAIL)

namespace KWin
{

namespace
{

constexpr bool kDefaultMotionBlurEnabled = false;
constexpr double kDefaultMotionBlurOpacity = 1.0;
constexpr int kMinBgTargetExtent = 256;
constexpr int kBgTargetGranularity = 64;

Rect toIntRect(const QRectF &rect)
{
    return RectF(rect).toAlignedRect();
}

int alignUp(int value, int alignment)
{
    return ((value + alignment - 1) / alignment) * alignment;
}

GLenum chooseBgFormat(const RenderTarget &renderTarget)
{
    if (const GLTexture *targetTex = renderTarget.texture()) {
        const GLenum fmt = targetTex->internalFormat();
        if (fmt == GL_RGBA16F || fmt == GL_RGB10_A2 || fmt == GL_RGBA16) {
            return fmt;
        }
    }

    const EglContext *ctx = EglContext::currentContext();
    if (ctx && ctx->supports16BitTextures() && renderTarget.colorDescription()) {
        const TransferFunction::Type tf = renderTarget.colorDescription()->transferFunction().type;
        if (tf == TransferFunction::linear || tf == TransferFunction::PerceptualQuantizer) {
            return GL_RGBA16F;
        }
    }

    return GL_RGBA8;
}

} // namespace

MotionBlurRenderer::MotionBlurRenderer() = default;
MotionBlurRenderer::~MotionBlurRenderer() = default;

void MotionBlurRenderer::configure(const KConfigGroup &config)
{
    m_enabled = config.readEntry("MotionBlurEnabled", kDefaultMotionBlurEnabled);
    m_opacity = float(std::max(0.0, config.readEntry("MotionBlurOpacity", kDefaultMotionBlurOpacity)));
}

Region MotionBlurRenderer::prepareFrame(ViewState &state, const Trail::FrameInput &input) const
{
    state.path = Trail::MotionBlurPath{};
    state.damage = Region();

    if (!m_enabled || m_opacity <= 0.0f) {
        resetViewState(state);
        return state.damage;
    }

    state.path = Trail::buildMotionBlurPath(state.anchor, input);
    if (!state.path.isValid()) {
        return state.damage;
    }

    const Rect viewBounds = toIntRect(input.viewBounds);
    for (std::size_t j = 0; j + 1 < state.path.points.size(); ++j) {
        const QRectF segRect = Trail::segmentSweptRect(state.path.points[j], state.path.points[j + 1], input.cursorShape);
        const Rect intSegRect = toIntRect(segRect);
        if (viewBounds.intersects(intSegRect)) {
            state.damage += intSegRect;
        }
    }

    if (state.damage.isEmpty()) {
        state.path = Trail::MotionBlurPath{};
    }

    return state.damage;
}

void MotionBlurRenderer::clearFrame(ViewState &state) const
{
    state.path = Trail::MotionBlurPath{};
    state.damage = Region();
}

void MotionBlurRenderer::resetViewState(ViewState &state) const
{
    state.anchor = Trail::MotionBlurAnchor{};
    state.path = Trail::MotionBlurPath{};
    state.damage = Region();
}

void MotionBlurRenderer::cleanupGL()
{
    m_blurShader.reset();
    m_blurShaderAttempted = false;
    m_bgTargets.clear();
    m_maxTexSize = 0;
    m_locBgSampler = -1;
    m_locHasBg = -1;
    m_locCursorTexMatrix = -1;
    m_locCursorSize = -1;
    m_locCursorInvSize = -1;
    m_locCursorHotspot = -1;
    m_locCursorOrigin = -1;
    m_locMaskCursor = -1;
    m_locOpacity = -1;
    m_locPointCount = -1;
    m_locPoints = -1;
}

MotionBlurRenderer::BgTarget *MotionBlurRenderer::ensureBgTarget(const QSize &neededSize, GLenum desiredFormat)
{
    if (neededSize.width() <= 0 || neededSize.height() <= 0) {
        return nullptr;
    }

    if (m_maxTexSize <= 0) {
        GLint maxTexSize = 4096;
        glGetIntegerv(GL_MAX_TEXTURE_SIZE, &maxTexSize);
        m_maxTexSize = std::max<GLint>(1, maxTexSize);
    }
    if (neededSize.width() > m_maxTexSize || neededSize.height() > m_maxTexSize) {
        return nullptr;
    }

    BgTarget *slot = nullptr;
    for (BgTarget &entry : m_bgTargets) {
        if (entry.requestedFormat == desiredFormat) {
            if (entry.texture && entry.fbo && entry.fbo->valid()
                && entry.texture->width() >= neededSize.width()
                && entry.texture->height() >= neededSize.height()) {
                return &entry;
            }
            slot = &entry;
            break;
        }
    }

    const int allocW = std::min(int(m_maxTexSize), std::max(kMinBgTargetExtent, alignUp(neededSize.width(), kBgTargetGranularity)));
    const int allocH = std::min(int(m_maxTexSize), std::max(kMinBgTargetExtent, alignUp(neededSize.height(), kBgTargetGranularity)));
    const QSize allocSize(allocW, allocH);

    if (slot) {
        slot->fbo.reset();
        slot->texture.reset();
        slot->actualFormat = 0;
    }

    GLenum chosenFormat = desiredFormat;
    std::unique_ptr<GLTexture> texture = GLTexture::allocate(chosenFormat, allocSize);
    if (!texture && chosenFormat != GL_RGBA8) {
        chosenFormat = GL_RGBA8;
        texture = GLTexture::allocate(chosenFormat, allocSize);
    }
    if (!texture) {
        return nullptr;
    }

    texture->setFilter(GL_NEAREST);
    texture->setWrapMode(GL_CLAMP_TO_EDGE);
    auto fbo = std::make_unique<GLFramebuffer>(texture.get());
    if (!fbo->valid()) {
        return nullptr;
    }

    if (!slot) {
        m_bgTargets.push_back(BgTarget{
            .requestedFormat = desiredFormat,
            .actualFormat = chosenFormat,
            .texture = std::move(texture),
            .fbo = std::move(fbo),
        });
        slot = &m_bgTargets.back();
    } else {
        slot->actualFormat = chosenFormat;
        slot->texture = std::move(texture);
        slot->fbo = std::move(fbo);
    }

    qCDebug(TRAIL) << "allocated motion blur linear-blend background target:" << allocSize
                   << "requested" << Qt::hex << desiredFormat << "actual" << chosenFormat;
    return slot;
}

void MotionBlurRenderer::paint(const TrailRenderContext &ctx, const ViewState &state)
{
    if (!m_enabled || m_opacity <= 0.0f || !state.hasBlur() || !ctx.cursorTexture || !ctx.cursorShape.isValid()) {
        return;
    }
    if (!ensureShader()) {
        return;
    }

    const double scale = ctx.viewport.scale();
    const QSizeF deviceSize = ctx.cursorShape.size * scale;
    if (deviceSize.isEmpty()) {
        return;
    }
    const QPointF deviceHotspot = ctx.cursorShape.hotspot * scale;

    const Rect viewBounds = ctx.viewport.renderRect().toAlignedRect();
    const Rect logicalBounds = state.damage.boundingRect() & viewBounds;
    if (logicalBounds.isEmpty()) {
        return;
    }

    const RectF scaledBounds(logicalBounds.x() * scale,
                             logicalBounds.y() * scale,
                             logicalBounds.width() * scale,
                             logicalBounds.height() * scale);
    const Rect alignedDeviceBounds = scaledBounds.toAlignedRect();
    const QSize blitSize = alignedDeviceBounds.size();
    if (blitSize.isEmpty()) {
        return;
    }

    const GLboolean scissorWasEnabled = glIsEnabled(GL_SCISSOR_TEST);
    const GLboolean blendWasEnabled = glIsEnabled(GL_BLEND);
    GLint previousSource = GL_ONE;
    GLint previousDestination = GL_ONE_MINUS_SRC_ALPHA;
    glGetIntegerv(GL_BLEND_SRC_RGB, &previousSource);
    glGetIntegerv(GL_BLEND_DST_RGB, &previousDestination);

    // Copy the local background patch so the shader can composite in true
    // linear light. Disable scissor and blend around blitFromRenderTarget
    // because glBlitFramebuffer obeys GL_SCISSOR_TEST.
    bool hasBg = false;
    const GLenum desiredFormat = chooseBgFormat(ctx.renderTarget);
    BgTarget *bgTarget = ensureBgTarget(blitSize, desiredFormat);
    if (bgTarget) {
        if (scissorWasEnabled) {
            glDisable(GL_SCISSOR_TEST);
        }
        if (blendWasEnabled) {
            glDisable(GL_BLEND);
        }

        hasBg = bgTarget->fbo->blitFromRenderTarget(ctx.renderTarget,
                                                    ctx.viewport,
                                                    logicalBounds,
                                                    Rect(QPoint(0, 0), blitSize));

        if (scissorWasEnabled) {
            glEnable(GL_SCISSOR_TEST);
        }
    }

    QVector2D bgUvTL(0.0f, 0.0f);
    QVector2D bgUvTR(0.0f, 0.0f);
    QVector2D bgUvBR(0.0f, 0.0f);
    QVector2D bgUvBL(0.0f, 0.0f);
    if (hasBg) {
        const float uMax = float(blitSize.width()) / float(bgTarget->texture->width());
        const float vMax = float(blitSize.height()) / float(bgTarget->texture->height());
        const QMatrix4x4 bgTexMatrix = bgTarget->texture->matrix(NormalizedCoordinates);
        bgUvTL = (bgTexMatrix * QVector4D(0.0f, 0.0f, 0.0f, 1.0f)).toVector2D();
        bgUvTR = (bgTexMatrix * QVector4D(uMax, 0.0f, 0.0f, 1.0f)).toVector2D();
        bgUvBR = (bgTexMatrix * QVector4D(uMax, vMax, 0.0f, 1.0f)).toVector2D();
        bgUvBL = (bgTexMatrix * QVector4D(0.0f, vMax, 0.0f, 1.0f)).toVector2D();
    }

    const float x0 = float(alignedDeviceBounds.left());
    const float y0 = float(alignedDeviceBounds.top());
    const float x1 = float(alignedDeviceBounds.right());
    const float y1 = float(alignedDeviceBounds.bottom());

    const std::array<GLVertex2D, 6> quad = {
        GLVertex2D{QVector2D(x0, y0), bgUvTL},
        GLVertex2D{QVector2D(x1, y0), bgUvTR},
        GLVertex2D{QVector2D(x1, y1), bgUvBR},
        GLVertex2D{QVector2D(x0, y0), bgUvTL},
        GLVertex2D{QVector2D(x1, y1), bgUvBR},
        GLVertex2D{QVector2D(x0, y1), bgUvBL},
    };

    const std::size_t pointCount = std::min(state.path.points.size(), Trail::kMaxMotionBlurPoints);
    std::array<float, Trail::kMaxMotionBlurPoints * 4> packedPoints{};
    for (std::size_t k = 0; k < pointCount; ++k) {
        const Trail::MotionBlurPoint &pt = state.path.points[k];
        const float px = float(double(pt.x) * scale);
        const float py = float(double(pt.y) * scale);
        float segLenPx = 0.0f;
        if (k + 1 < pointCount) {
            const Trail::MotionBlurPoint &next = state.path.points[k + 1];
            segLenPx = float(std::hypot(double(next.x - pt.x) * scale, double(next.y - pt.y) * scale));
        }
        packedPoints[k * 4 + 0] = px;
        packedPoints[k * 4 + 1] = py;
        packedPoints[k * 4 + 2] = pt.cumulativeWeight;
        packedPoints[k * 4 + 3] = segLenPx;
    }

    if (hasBg) {
        glDisable(GL_BLEND);
    } else {
        glEnable(GL_BLEND);
        glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    }

    const float width = float(deviceSize.width());
    const float height = float(deviceSize.height());
    const QMatrix4x4 cursorTexMatrix = ctx.cursorTexture->matrix(NormalizedCoordinates);

    ShaderBinder shader(m_blurShader.get());
    m_blurShader->setUniform(GLShader::Mat4Uniform::ModelViewProjectionMatrix, ctx.viewport.projectionMatrix());
    m_blurShader->setUniform(GLShader::IntUniform::Sampler, 0);
    m_blurShader->setColorspaceUniforms(ColorDescription::sRGB, ctx.renderTarget.colorDescription(), RenderingIntent::Perceptual);

    if (m_locBgSampler >= 0) {
        m_blurShader->setUniform(m_locBgSampler, 1);
    }
    if (m_locHasBg >= 0) {
        m_blurShader->setUniform(m_locHasBg, hasBg ? 1 : 0);
    }
    if (m_locCursorTexMatrix >= 0) {
        m_blurShader->setUniform(m_locCursorTexMatrix, cursorTexMatrix);
    }
    if (m_locCursorSize >= 0) {
        m_blurShader->setUniform(m_locCursorSize, QVector2D(width, height));
    }
    if (m_locCursorInvSize >= 0) {
        m_blurShader->setUniform(m_locCursorInvSize, QVector2D(1.0f / width, 1.0f / height));
    }
    if (m_locCursorHotspot >= 0) {
        m_blurShader->setUniform(m_locCursorHotspot, QVector2D(float(deviceHotspot.x()), float(deviceHotspot.y())));
    }
    const float effectiveOpacity = state.path.stationary ? std::min(m_opacity, 1.0f) : m_opacity;
    if (m_locOpacity >= 0) {
        m_blurShader->setUniform(m_locOpacity, effectiveOpacity);
    }
    const bool maskCursor = !ctx.hideSystemCursor && ctx.hasHead && width > 0.0f && height > 0.0f;
    if (m_locMaskCursor >= 0) {
        m_blurShader->setUniform(m_locMaskCursor, maskCursor ? 1 : 0);
    }
    if (maskCursor && m_locCursorOrigin >= 0) {
        const QVector2D headOrigin(float(ctx.headPos.x() * scale - deviceHotspot.x()),
                                   float(ctx.headPos.y() * scale - deviceHotspot.y()));
        m_blurShader->setUniform(m_locCursorOrigin, headOrigin);
    }
    if (m_locPointCount >= 0) {
        m_blurShader->setUniform(m_locPointCount, int(pointCount));
    }
    if (m_locPoints >= 0) {
        glUniform4fv(m_locPoints, GLsizei(pointCount), packedPoints.data());
    }

    glActiveTexture(GL_TEXTURE0);
    ctx.cursorTexture->bind();
    if (hasBg) {
        glActiveTexture(GL_TEXTURE1);
        bgTarget->texture->bind();
    }

    GLVertexBuffer *vbo = GLVertexBuffer::streamingBuffer();
    vbo->reset();
    vbo->setVertices(quad);
    vbo->render(GL_TRIANGLES);

    if (hasBg) {
        glActiveTexture(GL_TEXTURE1);
        bgTarget->texture->unbind();
    }
    glActiveTexture(GL_TEXTURE0);
    ctx.cursorTexture->unbind();

    glBlendFunc(previousSource, previousDestination);
    if (blendWasEnabled) {
        glEnable(GL_BLEND);
    } else {
        glDisable(GL_BLEND);
    }
}

bool MotionBlurRenderer::ensureShader()
{
    if (m_blurShader) {
        return true;
    }
    if (m_blurShaderAttempted) {
        return false;
    }
    m_blurShaderAttempted = true;

    const EglContext *ctx = EglContext::currentContext();
    const bool isGLES = ctx && ctx->openglVersionString().startsWith("OpenGL ES");

    const QByteArray header = isGLES
        ? QByteArrayLiteral("#version 300 es\nprecision highp float;\n")
        : QByteArrayLiteral("#version 140\n");

    const QByteArray vertexSource = header + QByteArrayLiteral(R"(
in vec2 position;
in vec2 texcoord;

uniform mat4 modelViewProjectionMatrix;

out vec2 v_devicePos;
out vec2 v_bgTexcoord;

void main()
{
    v_devicePos = position;
    v_bgTexcoord = texcoord;
    gl_Position = modelViewProjectionMatrix * vec4(position, 0.0, 1.0);
}
)");

    const QByteArray fragmentSource = header + QByteArrayLiteral(R"(
#include "colormanagement.glsl"

uniform sampler2D sampler;
uniform sampler2D u_bgSampler;
uniform int u_hasBg;
uniform mat4 u_cursorTexMatrix;
uniform vec2 u_cursorSize;
uniform vec2 u_cursorInvSize;
uniform vec2 u_cursorHotspot;
uniform vec2 u_cursorOrigin;
uniform int u_maskCursor;
uniform float u_opacity;
uniform int u_pointCount;
uniform vec4 u_points[64];

in vec2 v_devicePos;
in vec2 v_bgTexcoord;

out vec4 fragColor;

void main()
{
    if (u_pointCount < 2 || u_opacity <= 0.0) {
        discard;
    }

    vec2 boxMin = v_devicePos + u_cursorHotspot - u_cursorSize;
    vec2 boxMax = v_devicePos + u_cursorHotspot;

    vec4 accumNits = vec4(0.0);
    int segCount = u_pointCount - 1;

    for (int j = 0; j < 63; ++j) {
        if (j >= segCount) {
            break;
        }

        vec2 A = u_points[j].xy;
        vec2 B = u_points[j + 1].xy;
        vec2 D = B - A;

        float uMin = 0.0;
        float uMax = 1.0;

        if (abs(D.x) > 1e-4) {
            float invDx = 1.0 / D.x;
            float t0 = (boxMin.x - A.x) * invDx;
            float t1 = (boxMax.x - A.x) * invDx;
            uMin = max(uMin, min(t0, t1));
            uMax = min(uMax, max(t0, t1));
        } else if (A.x < boxMin.x || A.x > boxMax.x) {
            continue;
        }

        if (abs(D.y) > 1e-4) {
            float invDy = 1.0 / D.y;
            float t0 = (boxMin.y - A.y) * invDy;
            float t1 = (boxMax.y - A.y) * invDy;
            uMin = max(uMin, min(t0, t1));
            uMax = min(uMax, max(t0, t1));
        } else if (A.y < boxMin.y || A.y > boxMax.y) {
            continue;
        }

        if (uMax <= uMin) {
            continue;
        }

        float segWeight = u_points[j + 1].z - u_points[j].z;
        if (segWeight <= 0.0) {
            continue;
        }

        float overlapDu = uMax - uMin;
        float overlapPx = overlapDu * u_points[j].w;
        int taps = clamp(int(ceil(overlapPx)), 1, 128);
        float invTaps = 1.0 / float(taps);
        float tapWeight = segWeight * overlapDu * invTaps;
        float duStep = overlapDu * invTaps;

        for (int t = 0; t < 128; ++t) {
            if (t >= taps) {
                break;
            }
            float u = uMin + (float(t) + 0.5) * duStep;
            vec2 p = A + u * D;
            vec2 uv = clamp((v_devicePos - (p - u_cursorHotspot)) * u_cursorInvSize, vec2(0.0), vec2(1.0));
            vec2 mappedUv = (u_cursorTexMatrix * vec4(uv, 0.0, 1.0)).xy;
            vec4 tap = texture(sampler, mappedUv);
            if (tap.a > 0.0001) {
                accumNits += sourceEncodingToNitsInDestinationColorspace(tap) * tapWeight;
            }
        }
    }

    if (accumNits.a <= 0.0001) {
        discard;
    }

    float headMask = 1.0;
    if (u_maskCursor != 0) {
        vec2 headUv = (v_devicePos - u_cursorOrigin) * u_cursorInvSize;
        if (headUv.x >= 0.0 && headUv.x <= 1.0 && headUv.y >= 0.0 && headUv.y <= 1.0) {
            vec2 mappedHeadUv = (u_cursorTexMatrix * vec4(headUv, 0.0, 1.0)).xy;
            headMask = 1.0 - texture(sampler, mappedHeadUv).a;
        }
    }

    float boostedAlpha = min(accumNits.a * u_opacity, 1.0);
    float effAlpha = boostedAlpha * headMask;
    if (effAlpha <= 0.001) {
        discard;
    }
    vec4 eff = vec4(accumNits.rgb * (effAlpha / accumNits.a), effAlpha);

    if (u_hasBg != 0) {
        vec4 bgEncoded = texture(u_bgSampler, v_bgTexcoord);
        vec4 bgNits = (bgEncoded.a > 0.0001)
            ? encodingToNits(bgEncoded,
                             destinationNamedTransferFunction,
                             destinationTransferFunctionParams.x,
                             destinationTransferFunctionParams.y)
            : vec4(0.0);

        vec4 outNits;
        outNits.rgb = eff.rgb + bgNits.rgb * (1.0 - eff.a);
        outNits.a = clamp(eff.a + bgNits.a * (1.0 - eff.a), 0.0, 1.0);
        if (destinationNamedTransferFunction != linear_EOTF) {
            outNits.rgb = max(outNits.rgb, vec3(destinationTransferFunctionParams.x * outNits.a));
        }
        fragColor = nitsToDestinationEncoding(outNits);
    } else {
        vec4 encoded = nitsToDestinationEncoding(eff);
        float compAlpha = pow(clamp(eff.a, 0.0, 1.0), 1.0 / 2.2);
        float ratio = compAlpha / max(eff.a, 0.001);
        fragColor = vec4(encoded.rgb * ratio, compAlpha);
    }
}
)");

    m_blurShader = ShaderManager::instance()->loadShaderFromCode(vertexSource, fragmentSource);
    if (!m_blurShader) {
        qCWarning(TRAIL) << "failed to compile motion blur Multi-Tap Gather shader";
        return false;
    }

    m_locBgSampler = m_blurShader->uniformLocation("u_bgSampler");
    m_locHasBg = m_blurShader->uniformLocation("u_hasBg");
    m_locCursorTexMatrix = m_blurShader->uniformLocation("u_cursorTexMatrix");
    m_locCursorSize = m_blurShader->uniformLocation("u_cursorSize");
    m_locCursorInvSize = m_blurShader->uniformLocation("u_cursorInvSize");
    m_locCursorHotspot = m_blurShader->uniformLocation("u_cursorHotspot");
    m_locCursorOrigin = m_blurShader->uniformLocation("u_cursorOrigin");
    m_locMaskCursor = m_blurShader->uniformLocation("u_maskCursor");
    m_locOpacity = m_blurShader->uniformLocation("u_opacity");
    m_locPointCount = m_blurShader->uniformLocation("u_pointCount");
    m_locPoints = m_blurShader->uniformLocation("u_points");
    if (m_locPoints < 0) {
        m_locPoints = m_blurShader->uniformLocation("u_points[0]");
    }

    qCDebug(TRAIL) << "compiled motion blur Multi-Tap Gather shader (GLES:" << isGLES << ")";
    return true;
}

} // namespace KWin
