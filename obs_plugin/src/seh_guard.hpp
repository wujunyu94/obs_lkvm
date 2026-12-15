#pragma once

#include <obs-module.h>

#include <exception>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace obs_lkvm {

inline int seh_exception_filter(unsigned long code) noexcept {
    if (code == EXCEPTION_STACK_OVERFLOW || code == 0xC0000374UL) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    return EXCEPTION_EXECUTE_HANDLER;
}

inline bool seh_trampoline(void (*thunk)(void*), void* ctx, unsigned long* out_code) noexcept {
    __try {
        thunk(ctx);
        return true;
    } __except (seh_exception_filter(GetExceptionCode())) {
        if (out_code) {
            *out_code = GetExceptionCode();
        }
        return false;
    }
}

template <typename Fn>
bool safe_guard(const char* site, Fn&& fn) noexcept {
    struct State {
        const char* site;
        Fn* fn;
        bool ok;
    };
    State st{site, &fn, false};

    auto thunk = [](void* raw) {
        auto* s = static_cast<State*>(raw);
        try {
            (*(s->fn))();
            s->ok = true;
        } catch (const std::exception& ex) {
            blog(LOG_ERROR, "[obs-lkvm] C++ exception in %s: %s", s->site, ex.what());
        }
    };

    unsigned long seh_code = 0;
    if (!seh_trampoline(thunk, &st, &seh_code)) {
        if (seh_code == 0xE06D7363UL) {
            blog(LOG_ERROR, "[obs-lkvm] Unknown C++ exception in %s", site);
        } else {
            blog(LOG_ERROR, "[obs-lkvm] SEH exception (0x%08lX) caught in %s", seh_code, site);
        }
        return false;
    }
    return st.ok;
}

} // namespace obs_lkvm
