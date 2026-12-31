/*
 * system.brightness for the quick app demo without SYSTEM_BRIGHTNESS_SERVICE.
 *
 * The upstream brightness_impl.cpp drives the brightness service through
 * libuv; with the service absent its setKeepScreenOn() dereferences a NULL
 * handle and resets the board. pages/index of demo/agent_ui calls
 * setKeepScreenOn() before anything else, so this implementation answers
 * every method with fixed defaults and keeps the page running.
 */

#include "feature_exports.h"
#include "feature_log.h"
#include "brightness.h"

namespace {

constexpr int kDefaultValue = 100; /* percent reported by getValue() */
constexpr int kDefaultMode = 0;    /* manual mode reported by getMode()/getValue() */

bool valid(FeatureInstanceHandle feature, FtCallbackId cid)
{
    return cid && FeatureCheckCallbackId(feature, cid);
}

void reply(FeatureInstanceHandle feature, FtCallbackId success, FtCallbackId fail,
    FtCallbackId complete, bool withValue)
{
    if (withValue) {
        system_brightness_GetValueModeSuccCBParam value = { kDefaultValue, kDefaultMode };
        if (valid(feature, success)) {
            system_brightness_getValue_succ_cb_invoke(feature, success, &value);
        }
    } else if (valid(feature, success)) {
        system_brightness_setValue_succ_cb_invoke(feature, success);
    }
    if (valid(feature, complete)) {
        FeatureInvokeCallback(feature, complete);
    }
    if (success) {
        FeatureRemoveCallback(feature, success);
    }
    if (fail) {
        FeatureRemoveCallback(feature, fail);
    }
    if (complete) {
        FeatureRemoveCallback(feature, complete);
    }
}

} // namespace

void system_brightness_wrap_getValue(FeatureInstanceHandle feature, AppendData adata,
    system_brightness_GetValueParam* param)
{
    FEATURE_LOG_INFO("[brightness] getValue -> %d", kDefaultValue);
    reply(feature, param->success, param->fail, param->complete, true);
}

void system_brightness_wrap_setValue(FeatureInstanceHandle feature, AppendData adata,
    system_brightness_SetValueParam* param)
{
    FEATURE_LOG_INFO("[brightness] setValue %d (ignored)", param->value);
    reply(feature, param->success, param->fail, param->complete, false);
}

void system_brightness_wrap_getMode(FeatureInstanceHandle feature, AppendData adata,
    system_brightness_GetModeParam* param)
{
    FEATURE_LOG_INFO("[brightness] getMode -> %d", kDefaultMode);
    reply(feature, param->success, param->fail, param->complete, true);
}

void system_brightness_wrap_setMode(FeatureInstanceHandle feature, AppendData adata,
    system_brightness_SetModeParam* param)
{
    FEATURE_LOG_INFO("[brightness] setMode %d (ignored)", param->mode);
    reply(feature, param->success, param->fail, param->complete, false);
}

void system_brightness_wrap_setKeepScreenOn(FeatureInstanceHandle feature, AppendData adata,
    system_brightness_SetKeepScreenOnParam* param)
{
    FEATURE_LOG_INFO("[brightness] setKeepScreenOn %d (ignored)", param->keepScreenOn);
    reply(feature, param->success, param->fail, param->complete, false);
}

void system_brightness_set_onbrightnesschanged(FeatureInstanceHandle handle, AppendData adata,
    FtCallbackId onbrightnesschanged)
{
    (void)handle;
    (void)adata;
    (void)onbrightnesschanged;
}

void system_brightness_set_onmodechanged(FeatureInstanceHandle handle, AppendData adata,
    FtCallbackId onmodechanged)
{
    (void)handle;
    (void)adata;
    (void)onmodechanged;
}

void system_brightness_onRegister(const char* feature_name)
{
    (void)feature_name;
}

void system_brightness_onCreate(FeatureRuntimeContext ctx, FeatureProtoHandle handle)
{
    (void)ctx;
    (void)handle;
}

void system_brightness_onRequired(FeatureRuntimeContext ctx, FeatureInstanceHandle handle)
{
    (void)ctx;
    (void)handle;
}

void system_brightness_onDetached(FeatureRuntimeContext ctx, FeatureInstanceHandle handle)
{
    (void)ctx;
    (void)handle;
}

void system_brightness_onDestroy(FeatureRuntimeContext ctx, FeatureProtoHandle handle)
{
    (void)ctx;
    (void)handle;
}

void system_brightness_onUnregister(const char* feature_name)
{
    (void)feature_name;
}
