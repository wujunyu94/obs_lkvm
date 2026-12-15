#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <random>
#include <utility>
#include <vector>

namespace lkvm::hid {

struct BezierRelTrajectory {
    double angle_deg = 0.0;
    double distance_px = 0.0;
    int total_dx = 0;
    int total_dy = 0;
    std::vector<std::pair<int16_t, int16_t>> steps;
};

struct BezierAbsTrajectory {
    double angle_deg = 0.0;
    double start_nx = 0.5;
    double start_ny = 0.5;
    double end_nx = 0.5;
    double end_ny = 0.5;
    std::vector<std::pair<int16_t, int16_t>> points;
};

namespace detail {

inline double minimum_jerk(double t) noexcept {
    const double u = std::clamp(t, 0.0, 1.0);
    const double u2 = u * u;
    const double u3 = u2 * u;
    return u3 * (10.0 + u * (-15.0 + 6.0 * u));
}

inline std::pair<double, double> eval_cubic_bezier(
    double p0x, double p0y,
    double p1x, double p1y,
    double p2x, double p2y,
    double p3x, double p3y,
    double u) noexcept {
    const double t = std::clamp(u, 0.0, 1.0);
    const double it = 1.0 - t;
    const double b0 = it * it * it;
    const double b1 = 3.0 * it * it * t;
    const double b2 = 3.0 * it * t * t;
    const double b3 = t * t * t;
    return {
        b0 * p0x + b1 * p1x + b2 * p2x + b3 * p3x,
        b0 * p0y + b1 * p1y + b2 * p2y + b3 * p3y,
    };
}

inline uint64_t next_test_seed() noexcept {
    std::random_device rd;
    const uint64_t hi = static_cast<uint64_t>(rd());
    const uint64_t lo = static_cast<uint64_t>(rd());
    return (hi << 32) ^ lo ^ 0x9E3779B97F4A7C15ULL;
}

inline int16_t norm_to_abs_i16(double n) noexcept {
    const double c = std::clamp(n, 0.0, 1.0);
    const long long v = std::llround(c * 65535.0) - 32768LL;
    return static_cast<int16_t>(std::clamp<long long>(v, -32768LL, 32767LL));
}

} // namespace detail

// Generate a smooth single-stroke random-direction cubic Bezier relative trajectory
// with minimum-jerk velocity profile and sub-pixel residual carry (zero clicks).
inline BezierRelTrajectory generate_random_bezier_rel(
    int steps = 24,
    double min_dist_px = 95.0,
    double max_dist_px = 160.0,
    uint64_t seed = 0) {
    constexpr double kPi = 3.14159265358979323846;
    const int n = std::clamp(steps, 8, 120);
    const double lo_d = std::max(12.0, std::min(min_dist_px, max_dist_px));
    const double hi_d = std::max(lo_d, max_dist_px);

    std::mt19937_64 rng(seed != 0 ? seed : detail::next_test_seed());
    std::uniform_real_distribution<double> ang_dist(0.0, 2.0 * kPi);
    std::uniform_real_distribution<double> len_dist(lo_d, hi_d);
    std::uniform_real_distribution<double> bend_mag(0.14, 0.30);
    std::uniform_real_distribution<double> bend_ratio(0.35, 1.05);
    std::uniform_int_distribution<int> sign_dist(0, 1);

    const double theta = ang_dist(rng);
    const double dist = len_dist(rng);
    const double cos_t = std::cos(theta);
    const double sin_t = std::sin(theta);
    const double end_x = dist * cos_t;
    const double end_y = dist * sin_t;

    // Perpendicular unit vector for organic Bezier arc curvature.
    const double nx = -sin_t;
    const double ny = cos_t;
    const double side = sign_dist(rng) ? 1.0 : -1.0;
    const double c1 = side * dist * bend_mag(rng);
    const double c2 = side * dist * bend_mag(rng) * bend_ratio(rng);

    const double p1x = 0.32 * end_x + c1 * nx;
    const double p1y = 0.32 * end_y + c1 * ny;
    const double p2x = 0.68 * end_x + c2 * nx;
    const double p2y = 0.68 * end_y + c2 * ny;

    BezierRelTrajectory out{};
    out.angle_deg = theta * (180.0 / kPi);
    out.distance_px = dist;
    out.steps.reserve(static_cast<size_t>(n));

    int acc_x = 0;
    int acc_y = 0;
    for (int i = 1; i <= n; ++i) {
        const double u = detail::minimum_jerk(static_cast<double>(i) / static_cast<double>(n));
        const auto [px, py] = detail::eval_cubic_bezier(0.0, 0.0, p1x, p1y, p2x, p2y, end_x, end_y, u);
        const int target_x = static_cast<int>(std::llround(px));
        const int target_y = static_cast<int>(std::llround(py));
        const int dx = target_x - acc_x;
        const int dy = target_y - acc_y;
        acc_x += dx;
        acc_y += dy;
        out.steps.emplace_back(
            static_cast<int16_t>(std::clamp(dx, -32768, 32767)),
            static_cast<int16_t>(std::clamp(dy, -32768, 32767)));
    }
    out.total_dx = acc_x;
    out.total_dy = acc_y;
    return out;
}

// Generate a smooth single-stroke random-direction cubic Bezier absolute trajectory
// inside the safe central screen region [0.12..0.88] mapped to [-32768..32767] (zero clicks).
inline BezierAbsTrajectory generate_random_bezier_abs(
    double start_nx = 0.5,
    double start_ny = 0.5,
    int steps = 24,
    double min_norm_dist = 0.08,
    double max_norm_dist = 0.14,
    uint64_t seed = 0) {
    constexpr double kPi = 3.14159265358979323846;
    const int n = std::clamp(steps, 8, 120);
    const double sx = std::clamp(start_nx, 0.25, 0.75);
    const double sy = std::clamp(start_ny, 0.25, 0.75);
    const double lo_d = std::clamp(std::min(min_norm_dist, max_norm_dist), 0.03, 0.20);
    const double hi_d = std::clamp(std::max(min_norm_dist, max_norm_dist), lo_d, 0.22);

    std::mt19937_64 rng(seed != 0 ? seed : detail::next_test_seed());
    std::uniform_real_distribution<double> ang_dist(0.0, 2.0 * kPi);
    std::uniform_real_distribution<double> len_dist(lo_d, hi_d);
    std::uniform_real_distribution<double> bend_mag(0.14, 0.30);
    std::uniform_real_distribution<double> bend_ratio(0.35, 1.05);
    std::uniform_int_distribution<int> sign_dist(0, 1);

    const double theta = ang_dist(rng);
    const double dist = len_dist(rng);
    const double dx = dist * std::cos(theta);
    // Slight aspect compensation so motion feels round on 16:9 monitors while staying well inside [0.12..0.88].
    const double dy = dist * 1.35 * std::sin(theta);

    const double ex = std::clamp(sx + dx, 0.14, 0.86);
    const double ey = std::clamp(sy + dy, 0.14, 0.86);
    const double rdx = ex - sx;
    const double rdy = ey - sy;
    const double rlen = std::hypot(rdx, rdy);
    const double nx = (rlen > 1e-6) ? (-rdy / rlen) : 0.0;
    const double ny = (rlen > 1e-6) ? (rdx / rlen) : 1.0;

    const double side = sign_dist(rng) ? 1.0 : -1.0;
    const double c1 = side * rlen * bend_mag(rng);
    const double c2 = side * rlen * bend_mag(rng) * bend_ratio(rng);

    const double p1x = std::clamp(sx + 0.32 * rdx + c1 * nx, 0.10, 0.90);
    const double p1y = std::clamp(sy + 0.32 * rdy + c1 * ny, 0.10, 0.90);
    const double p2x = std::clamp(sx + 0.68 * rdx + c2 * nx, 0.10, 0.90);
    const double p2y = std::clamp(sy + 0.68 * rdy + c2 * ny, 0.10, 0.90);

    BezierAbsTrajectory out{};
    out.angle_deg = theta * (180.0 / kPi);
    out.start_nx = sx;
    out.start_ny = sy;
    out.end_nx = ex;
    out.end_ny = ey;
    out.points.reserve(static_cast<size_t>(n + 1));
    out.points.emplace_back(detail::norm_to_abs_i16(sx), detail::norm_to_abs_i16(sy));
    for (int i = 1; i <= n; ++i) {
        const double u = detail::minimum_jerk(static_cast<double>(i) / static_cast<double>(n));
        const auto [px, py] = detail::eval_cubic_bezier(sx, sy, p1x, p1y, p2x, p2y, ex, ey, u);
        out.points.emplace_back(detail::norm_to_abs_i16(px), detail::norm_to_abs_i16(py));
    }
    return out;
}

} // namespace lkvm::hid
