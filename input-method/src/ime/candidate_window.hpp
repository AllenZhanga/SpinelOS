#pragma once

#include "candidate_renderer.hpp"
#include <functional>
#include <memory>
#include <utility>

struct wl_compositor;
struct wl_shm;
struct wl_surface;
struct zwp_input_method_v2;

namespace spinel::ime {

class CandidateWindow {
public:
    CandidateWindow(wl_compositor *compositor, wl_shm *shm, zwp_input_method_v2 *method,
                    std::function<void()> flush, std::function<std::pair<int, int>(void *)> output_info,
                    std::function<void(const char *)> error);
    ~CandidateWindow();
    void update(CandidateView view);
    void set_light(bool light);
    void refresh_outputs();
    void remove_output(void *output);
    wl_surface *surface() const;
    int hit(double x, double y, std::uint64_t revision) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace spinel::ime
