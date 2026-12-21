#pragma once

#include "rd_bridge/live/d3d12_render_bridge.hpp"
#include "horizon/lod_render_d3d12/v2_gpu_renderer.hpp"
#include <algorithm>
#include <cmath>

namespace horizon::rd::live {

// Present numbers belong to the swap chain. Export serials belong to the shaderpack.
// Join them only after the renderer actually wrote a header, never by counting submissions.
struct VoxyCameraHistory {
    struct Sample {
        std::uint64_t present{};
        std::uint32_t serial{};
        std::shared_ptr<const CameraState> clear;
    };
    // Readback can be 16 exports old; keep its three predecessor candidates as well.
    std::array<Sample, 24> samples{};
    std::uint64_t identity{}, generation{};
    unsigned lag{1}, lastFeedback{};
    std::uint64_t uncertainUntil{};
    std::array<float,2> focalScale{1,1};

    const Sample* at(std::uint64_t present, unsigned age) const {
        if (age > present) return nullptr;
        const auto& s = samples[(present-age) % samples.size()];
        return s.clear && s.present == present-age ? &s : nullptr;
    }

    void record(std::uint64_t present, std::shared_ptr<const CameraState> camera) {
        auto& s = samples[present % samples.size()];
        if (!s.clear || s.present != present) s = {present,0,std::move(camera)};
    }

    const Sample* select(std::uint64_t present, unsigned preferred) const {
        const Sample* best{};
        for (unsigned age=0; age<=5; ++age) {
            const auto* s = at(present,age);
            if (s && (!best || std::abs(int(age)-int(preferred)) <
                               std::abs(int(present-best->present)-int(preferred)))) best = s;
        }
        return best;
    }

    void observe(std::uint64_t present, const render::v2::VoxyCameraFeedback& feedback) {
        if (!feedback.serial || feedback.serial == lastFeedback) return;
        lastFeedback = feedback.serial;
        const auto stamp = std::ranges::find(samples,feedback.serial,&Sample::serial);
        if (stamp == samples.end() || !stamp->clear) return;
        const auto error = [&](unsigned age) {
            const auto* s = at(stamp->present,age);
            if (!s) return 10.0F;
            const auto& m = s->clear->view;
            float d{};
            for (unsigned i=0; i<3; ++i) {
                const float delta = feedback.forward[i] + m[4*i+2];
                d += delta*delta;
            }
            return d;
        };
        unsigned best = lag;
        for (unsigned age=0; age<=3; ++age)
            if (error(age) + 1e-7F < error(best)) best = age;
        // An intermediate mouse pose might match none of the available CPU samples.
        // Keep the established phase in that case. A stationary tie also preserves it.
        const float bestErr = error(best);
        if (!std::isfinite(bestErr) || bestErr > 1e-5F) {
            uncertainUntil = present+2;
            return;
        }
        lag = best;
        const auto& proj = at(stamp->present,lag)->clear->proj;
        for (unsigned i=0; i<2; ++i) {
            if (!std::isfinite(proj[5*i]) || std::abs(proj[5*i]) < 1e-6F) {
                focalScale[i] = 1.0F;
                continue;
            }
            const float ratio = feedback.focal[i] / proj[5*i];
            // Correct viewport rounding, never replay an old zoom or a broken projection.
            focalScale[i] = std::isfinite(ratio) && std::abs(ratio-1) < 0.005F ? ratio : 1.0F;
        }
    }
};

} // namespace horizon::rd::live
