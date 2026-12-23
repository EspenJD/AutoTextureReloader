#pragma once

#include <Geode/Result.hpp>
#include <Geode/loader/Event.hpp>
#include <Geode/loader/EventExport.hpp>

#include <cmath>

namespace cocos2d { class CCTexture2D; }

// The part of Extra High Quality's API which is needed here. Without that mod
// the call returns an error.
#pragma push_macro("MY_MOD_ID")
#undef MY_MOD_ID
#define MY_MOD_ID "snix.extra_high_quality"
namespace extra_high {
GEODE_EVENT_EXPORT(geode::Result<float>, getTextureScaleMultiplier, (cocos2d::CCTexture2D* texture), (texture));
}
#undef MY_MOD_ID
#pragma pop_macro("MY_MOD_ID")

namespace atr {

/**
 * How many pixels of an image one pixel of a frame stands for. That is one,
 * except that Extra High Quality doubles the resolution of "-xuhd" images and
 * halves the numbers from their plists.
 */
inline float imageScale(cocos2d::CCTexture2D* texture) {
    if (!texture) return 1;
    auto const scale = extra_high::getTextureScaleMultiplier(texture).unwrapOr(1.f);
    return std::isfinite(scale) && scale > 0 ? scale : 1.f;
}

}
