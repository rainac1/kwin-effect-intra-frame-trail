#pragma once

#include <array>
#include <cstddef>

/**
 * Width-of-zero hierarchical opacity math for the cursor array trail.
 * Deliberately free of any KWin or OpenGL dependency so it can be unit tested
 * without a compositor.
 */
namespace Trail
{

/** Opacity attenuation curve applied to each dyadic trail level. */
enum class FadeMode
{
    Geometric,
};

/**
 * Maximum number of hierarchy levels (0 .. 64 for 64-bit std::size_t).
 * Level 0 is the primary cursor; levels 1..m correspond to m - ctz(k).
 */
inline constexpr std::size_t kMaxFadeLevels = 65;

/** Fixed sRGB inverse-gamma exponent used for linear-space opacity compensation. */
inline constexpr double kFadeGamma = 2.2;

/** Precomputed opacity table indexed by hierarchy level (0 .. kMaxFadeLevels - 1). */
using LevelOpacityTable = std::array<float, kMaxFadeLevels>;

/**
 * Parameters for width-of-zero layered trail opacity.
 *
 * Cursors in a frame are numbered k = 0 .. n - 1 from newest to oldest.
 * Cursor 0 occupies level 0 (full opacity 1.0). For k >= 1, with
 * m = floor(log2(n - 1)) + 1 = bit_width(n - 1) and v = countr_zero(k),
 * cursor k belongs to level L = m - v in [1, m]. Each level maps to a preset
 * perceived brightness p(L):
 * - Geometric: p(L) = pow(base, -L)
 * Final opacity always applies fixed 2.2 inverse-gamma compensation
 * pow(p(L), 1 / 2.2) for sRGB alpha blending.
 */
struct FractalOpacityConfig
{
    bool enabled = true;
    FadeMode mode = FadeMode::Geometric;
    double base = 1.618;
};

/**
 * Hierarchy level for cursor index @p k (0 = newest, n - 1 = oldest) in a
 * frame with @p totalCount (= n) cursors, derived from countr_zero(k).
 * Returns 0 for @p k == 0 or @p totalCount <= 1, otherwise m - ctz(k) in [1, m].
 */
int fractalSampleLevel(std::size_t k, std::size_t totalCount) noexcept;

/**
 * Preset perceived brightness in [0, 1] for hierarchy @p level (0 = full).
 */
double levelPerceivedBrightness(int level, const FractalOpacityConfig &config) noexcept;

/**
 * Apply fixed sRGB inverse-gamma compensation pow(brightness, 1 / kFadeGamma).
 */
double applyGammaCompensation(double brightness) noexcept;

/**
 * Precompute the final opacity lookup table for every hierarchy level
 * (0 .. kMaxFadeLevels - 1) from @p config. Intended to be computed once on
 * reconfigure rather than per frame.
 */
LevelOpacityTable buildLevelOpacities(const FractalOpacityConfig &config) noexcept;

/**
 * Opacity for cursor index @p k (0 = newest, n - 1 = oldest) in a frame with
 * @p totalCount (= n) cursors using a precomputed @p levelOpacities table.
 */
float fractalSampleOpacity(std::size_t k, std::size_t totalCount, const LevelOpacityTable &levelOpacities) noexcept;

/**
 * Opacity for cursor index @p k (0 = newest, n - 1 = oldest) in a frame with
 * @p totalCount (= n) cursors. Returns 1.0 when disabled or @p k == 0.
 */
float fractalSampleOpacity(std::size_t k, std::size_t totalCount, const FractalOpacityConfig &config) noexcept;

} // namespace Trail
