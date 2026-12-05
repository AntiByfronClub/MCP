#include "client/env/hooks/hooks.hpp"

#include "client/env/libs/closures/closures.hpp"
#include "client/env/libs/http/http.hpp"
#include "client/env/libs/misc/misc.hpp"
#include "client/env/libs/oth/oth.hpp"
#include "client/env/libs/reflection/reflection.hpp"
#include "core/globals.hpp"

#include <lapi.h>
#include <ldebug.h>
#include <lgc.h>

#include <cstring>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

lua_CFunction original_index = nullptr;
lua_CFunction original_newindex = nullptr;
lua_CFunction original_namecall = nullptr;
static const char g_NativeInstanceIndexKey = 0;

static const std::unordered_set<std::string_view> blocked_funcs = {
    "Load",
    "OpenScreenshotsFolder",
    "OpenVideosFolder",
    "AddCoreScriptLocal",
    "SaveScriptProfilingData",
    "GetRobuxBalance",
    "PerformPurchase",
    "PerformPurchaseV2",
    "PerformBulkPurchase",
    "PerformSubscriptionPurchase",
    "PerformSubscriptionPurchaseV2",
    "PerformCancelSubscription",
    "PromptPurchase",
    "PromptProductPurchase",
    "PromptGamePassPurchase",
    "PromptBundlePurchase",
    "PromptBulkPurchase",
    "PromptRobloxPurchase",
    "PromptThirdPartyPurchase",
    "PromptPremiumPurchase",
    "PromptSubscriptionPurchase",
    "PromptCancelSubscription",
    "PromptNativePurchase",
    "PromptNativePurchaseWithLocalPlayer",
    "PromptNativePurchaseWithLocalPlayerWithPaymentSessionId",
    "PromptNativePurchaseWithPaymentSessionId",
    "PromptCollectiblesPurchase",
    "PrepareCollectiblesPurchase",
    "GetUserSubscriptionPaymentHistoryAsync",
    "GetUserSubscriptionDetailsInternalAsync",
    "GetUserSubscriptionStatusAsync",
    "ReportAbuse",
    "ReportAbuseV3",
    "TakeScreenshot",
    "ToggleRecording",
    "OpenBrowserWindow",
    "OpenNativeOverlay",
    "ExecuteJavaScript",
    "ReturnToJavaScript",
    "SendCommand",
    "EmitHybridEvent",
    "OpenWeChatAuthWindow",
    "BroadcastNotification",
    "OpenUrl",
    "DetectUrl",
    "RegisterLuaUrl",
    "StartLuaUrlDelivery",
    "StopLuaUrlDelivery",
    "SwitchToSettingsApp",
    "SupportsSwitchToSettingsApp",
    "GetLastLuaUrl",
    "GetAndClearLastPendingUrl",
    "IsUrlRegistered",
    "RequestInternal",
    "requestInternal",
    "RequestAsync",
    "GetAsync",
    "PostAsync",
    "GetAsyncFullUrl",
    "PostAsyncFullUrl",
    "RequestLimitedAsync",
    "HttpRequestAsync",
    "GetApiV1",
    "InvokeAsync",
    "RegisterOpenCloud",
    "CaptureScreenshot",
    "CreatePostAsync",
    "DeleteCapture",
    "DeleteCapturesAsync",
    "GetCaptureFilePathAsync",
    "GetCaptureUploadDataAsync",
    "GetCaptureSizeAsync",
    "GetCaptureStorageSizeAsync",
    "RetrieveCaptures",
    "SaveCaptureToExternalStorage",
    "SaveCapturesToExternalStorageAsync",
    "SaveScreenshotCapture",
    "PromptSaveCapturesToGallery",
    "PromptShareCapture",
    "PostToFeedAsync",
    "Call",
    "GetLast",
    "GetMessageId",
    "GetProtocolMethodRequestMessageId",
    "GetProtocolMethodResponseMessageId",
    "MakeRequest",
    "Publish",
    "PublishProtocolMethodRequest",
    "PublishProtocolMethodResponse",
    "Subscribe",
    "SubscribeToProtocolMethodRequest",
    "SubscribeToProtocolMethodResponse",
    "GetCredentialsHeaders",
    "GetDeviceAccessToken",
    "GetDeviceIntegrityToken",
    "GetDeviceIntegrityTokenYield",
    "NoPromptApplyProfileConfiguration",
    "NoPromptCreateOutfit",
    "NoPromptDeleteOutfit",
    "NoPromptRenameOutfit",
    "NoPromptSaveAvatar",
    "NoPromptSaveAvatarThumbnailCustomization",
    "NoPromptSetFavorite",
    "NoPromptUpdateOutfit",
    "PerformCreateOutfitWithDescription",
    "PerformDeleteOutfit",
    "PerformRenameOutfit",
    "PerformSaveAvatarWithDescription",
    "PerformSetFavorite",
    "PerformUpdateOutfit",
    "PromptCreateOutfit",
    "PromptDeleteOutfit",
    "PromptRenameOutfit",
    "PromptSaveAvatar",
    "PromptSetFavorite",
    "PromptUpdateOutfit",
    "SetAllowInventoryReadAccess",
    "PromptAllowInventoryReadAccess",
    "SignalCreateOutfitFailed",
    "SignalCreateOutfitPermissionDenied",
    "SignalDeleteOutfitFailed",
    "SignalDeleteOutfitPermissionDenied",
    "SignalRenameOutfitFailed",
    "SignalRenameOutfitPermissionDenied",
    "SignalSaveAvatarPermissionDenied",
    "SignalSetFavoriteFailed",
    "SignalSetFavoritePermissionDenied",
    "SignalUpdateOutfitFailed",
    "SignalUpdateOutfitPermissionDenied",
    "GetLocalFileContents",
    "SetBaseUrl",
    "FetchAssetWithFormat",
    "RegisterUGCValidationFunction",
    "PerformManagedUpdate",
    "SetPurchasePromptIsShown",
    "DumpToFileAsync",
    "Run",
    "OpenInBrowser_DONOTUSE",
    "TryInstallPlugin",
    "PromptImportFile",
    "PromptImportFiles",
    "UninstallPlugin",
};

static const std::unordered_set<std::string_view> blocked_services = {
    "BrowserService",      "ScriptContext",  "ScriptProfilerService", "MicroProfilerService", "TestService",
    "StudioService",       "AccountService", "MessageBusService",     "OpenCloudService",     "HttpRbxApiService",
    "AvatarEditorService", "CaptureService", "LinkingService",
};

static inline std::string_view sanitize_key_view(const char* str, size_t len, std::string& scratch)
{
    if (!str || len == 0)
        return {};
    if (!std::memchr(str, '\0', len) && !std::memchr(str, '\1', len))
        return std::string_view(str, len);

    scratch.clear();
    scratch.reserve(len);
    for (size_t i = 0; i < len; i++)
    {
        if (str[i] != '\0' && str[i] != '\1')
            scratch += str[i];
    }
    return scratch;
}

static inline bool has_hooked_c_closure()
{
    return Closures::HookedCClosureCount.load(std::memory_order_acquire) > 0;
}

static bool is_executor_state(lua_State* L)
{
    if (!L || !L->userdata)
        return false;

    if (Oth::g_trampolineGameThread.load(std::memory_order_acquire) > 0)
        return false;

    auto* data = static_cast<RobloxExtraSpace*>(L->userdata);

    if (!data->Script.expired())
        return false;

    if (Oth::g_inTrampoline.load(std::memory_order_acquire) && data->Capabilities != Shared::MaxCapabilities)
        return false;

    if (data->Capabilities == Shared::MaxCapabilities)
        return true;

    if (Shared::ExploitThread && L == Shared::ExploitThread)
        return true;

    // Parallel Actor game scripts live in a separate VM; skip main-VM closure set lookups.
    if (Shared::RobloxState && L->global != Shared::RobloxState->global)
        return false;

    // A destroyed game LocalScript also has data->Script.expired() == true;
    // identify executor threads by capabilities or executor-tagged callstack frames.
    if (L->ci && L->base_ci)
    {
        for (CallInfo* ci = L->ci; ci > L->base_ci; --ci)
        {
            if (!ci->func || !ttisfunction(ci->func))
                continue;
            Closure* cl = clvalue(ci->func);
            if (!cl->isC)
            {
                if (cl->l.p && cl->l.p->userdata == &Shared::MaxCapabilities)
                    return true;
            }
            else
            {
                std::shared_lock<std::shared_mutex> lk(Shared::ExecutorClosuresMutex);
                if (Shared::ExecutorClosures.contains(cl))
                    return true;
            }
        }
    }

    return false;
}

#include "client/env/libs/signals/signals.hpp"

static int BindToRenderStep_Wrapper(lua_State* L)
{
    Signals::RecordRenderStepBinding(L);
    lua_pushvalue(L, lua_upvalueindex(1));
    lua_insert(L, 1);
    lua_call(L, lua_gettop(L) - 1, LUA_MULTRET);
    return lua_gettop(L);
}

static int UnbindFromRenderStep_Wrapper(lua_State* L)
{
    Signals::ForgetRenderStepBindingByArg(L);
    lua_pushvalue(L, lua_upvalueindex(1));
    lua_insert(L, 1);
    lua_call(L, lua_gettop(L) - 1, LUA_MULTRET);
    return lua_gettop(L);
}

static bool push_executor_method(lua_State* L, std::string_view key)
{
    if (key.empty() || (key[0] != 'H' && key[0] != 'G'))
        return false;

    lua_CFunction function = nullptr;
    const char* registryKey = nullptr;
    const char* debugName = nullptr;
    if (key == "HttpGet")
    {
        function = module::core::environment::c_http::http_get;
        registryKey = "module.instance_method.HttpGet";
        debugName = "HttpGet";
    }
    else if (key == "HttpGetAsync")
    {
        function = module::core::environment::c_http::http_get;
        registryKey = "module.instance_method.HttpGetAsync";
        debugName = "HttpGetAsync";
    }
    else if (key == "HttpPost")
    {
        function = module::core::environment::c_http::http_post;
        registryKey = "module.instance_method.HttpPost";
        debugName = "HttpPost";
    }
    else if (key == "HttpPostAsync")
    {
        function = module::core::environment::c_http::http_post;
        registryKey = "module.instance_method.HttpPostAsync";
        debugName = "HttpPostAsync";
    }
    else if (key == "GetObjects")
    {
        function = Miscellaneous::GetObjects;
        registryKey = "module.instance_method.GetObjects";
        debugName = "GetObjects";
    }
    else if (key == "GetObjectsAsync")
    {
        function = Miscellaneous::GetObjects;
        registryKey = "module.instance_method.GetObjectsAsync";
        debugName = "GetObjectsAsync";
    }
    else
        return false;

    lua_rawgetfield(L, LUA_REGISTRYINDEX, registryKey);
    if (!lua_isfunction(L, -1))
    {
        lua_pop(L, 1);
        lua_Continuation cont = (function == module::core::environment::c_http::http_get)
                                    ? module::core::environment::c_http::http_get_cont
                                    : nullptr;
        lua_pushcclosurek(L, function, debugName, 0, cont);
        lua_pushvalue(L, -1);
        lua_rawsetfield(L, LUA_REGISTRYINDEX, registryKey);
    }
    return true;
}

static inline void sync_executor_tls_capabilities(lua_State* L)
{
    if (!L || !L->userdata)
        return;

    auto* data = static_cast<RobloxExtraSpace*>(L->userdata);
    if (data->Capabilities != Shared::MaxCapabilities)
        return;

    const uintptr_t identity_ptr =
        Roblox::GetIdentityStruct(*reinterpret_cast<uintptr_t*>(Offsets::RobloxThread::IdentityPtr));
    if (!identity_ptr)
        return;

    auto* tlsId = reinterpret_cast<uint64_t*>(identity_ptr);
    auto* tlsCaps = reinterpret_cast<uint64_t*>(identity_ptr + Offsets::Capabilities::Capabilities);
    if (*tlsId != static_cast<uint64_t>(data->Identity) || (*tlsCaps & 0x3FULL) != 0x3FULL)
    {
        *tlsId = static_cast<uint64_t>(data->Identity);
        *tlsCaps = data->Capabilities;
    }
}

int index_hook(lua_State* L)
{
    sync_executor_tls_capabilities(L);

    if (!is_executor_state(L))
        return original_index(L);

    std::string scratch;
    std::string_view key;
    if (lua_isstring(L, 2))
    {
        size_t len = 0;
        const char* str = lua_tolstring(L, 2, &len);
        if (str)
            key = sanitize_key_view(str, len, scratch);
    }

    if (key.empty())
        return original_index(L);

    if (blocked_funcs.find(key) != blocked_funcs.end())
    {
        luaL_error(L, "attempt to access blocked function '%.*s'", static_cast<int>(key.size()), key.data());
        return 0;
    }

    if (push_executor_method(L, key))
        return 1;
    else if (key == "BindToRenderStep")
    {
        int res = original_index(L);
        if (res == 1 && lua_isfunction(L, -1))
        {
            lua_pushcclosure(L, BindToRenderStep_Wrapper, "BindToRenderStep", 1);
            return 1;
        }
        return res;
    }
    else if (key == "UnbindFromRenderStep")
    {
        int res = original_index(L);
        if (res == 1 && lua_isfunction(L, -1))
        {
            lua_pushcclosure(L, UnbindFromRenderStep_Wrapper, "UnbindFromRenderStep", 1);
            return 1;
        }
        return res;
    }

    const char* keyCStr = scratch.empty() ? key.data() : scratch.c_str();
    if (Reflection::try_push_overridden_property(L, 1, keyCStr))
        return 1;
    Reflection::ScopedScriptable scopedScriptable(L, 1, keyCStr);
    return original_index(L);
}

int newindex_hook(lua_State* L)
{
    sync_executor_tls_capabilities(L);

    if (!is_executor_state(L) || !lua_isstring(L, 2))
        return original_newindex(L);

    size_t len = 0;
    const char* str = lua_tolstring(L, 2, &len);
    std::string scratch;
    std::string_view key = str ? sanitize_key_view(str, len, scratch) : std::string_view{};

    // Record callback-property assignments (e.g. game.OnClose = func) so
    // getcallbackvalue can return them for instances whose native callback
    // chain is not readable (DataModel in particular).
    if (lua_isfunction(L, 3))
        Reflection::TrackCallbackValue(L, 1, 2, 3);
    else if (lua_isnil(L, 3))
        Reflection::ClearTrackedCallback(L, 1, 2);

    const char* keyCStr = scratch.empty() ? (key.empty() ? "" : key.data()) : scratch.c_str();
    Reflection::ScopedScriptable scopedScriptable(L, 1, keyCStr);
    return original_newindex(L);
}

int namecall_hook(lua_State* L)
{
    Closures::RestoreNamecallAtom(L);
    sync_executor_tls_capabilities(L);
    const bool executorState = is_executor_state(L);

    if (!executorState && !has_hooked_c_closure())
        return original_namecall(L);

    std::string scratch;
    std::string_view key;
    if (L->namecall)
    {
        const char* str = L->namecall->data;
        size_t len = L->namecall->len;
        if (str)
            key = sanitize_key_view(str, len, scratch);
    }

    if (key.empty())
        return original_namecall(L);

    if (executorState)
    {
        if (blocked_services.find(key) != blocked_services.end())
        {
            luaL_error(L, "attempt to access blocked service '%.*s'", static_cast<int>(key.size()), key.data());
            return 0;
        }

        if (blocked_funcs.find(key) != blocked_funcs.end())
        {
            luaL_error(L, "attempt to access blocked function '%.*s'", static_cast<int>(key.size()), key.data());
            return 0;
        }

        if (push_executor_method(L, key))
        {
            Closure* method = clvalue(luaA_toobject(L, -1));
            bool isHooked = false;
            {
                std::shared_lock<std::shared_mutex> lk(Closures::HookRecordsMutex);
                isHooked = Closures::HookRecords.contains(method);
            }
            if (isHooked)
            {
                lua_insert(L, 1);
                luaD_callint(L, L->base, LUA_MULTRET, lua_isyieldable(L) != 0);
                return Closures::finish_yieldable_call(L);
            }
            lua_pop(L, 1);
        }
        if (key == "HttpGet" || key == "HttpGetAsync")
            return module::core::environment::c_http::http_get(L);
        else if (key == "HttpPost" || key == "HttpPostAsync")
            return module::core::environment::c_http::http_post(L);
        else if (key == "GetObjects" || key == "GetObjectsAsync")
            return Miscellaneous::GetObjects(L);
        else if (key == "BindToRenderStep")
        {
            Signals::RecordRenderStepBinding(L);
            return original_namecall(L);
        }
        else if (key == "UnbindFromRenderStep")
        {
            Signals::ForgetRenderStepBindingByArg(L);
            return original_namecall(L);
        }
    }

    if (!has_hooked_c_closure() || (Shared::RobloxState && L->global != Shared::RobloxState->global))
        return original_namecall(L);

    // A shared method hook applies to every caller of that closure, including
    // ordinary game threads. Executor-specific methods remain in the gate above.
    // A bound method closure and the generic __namecall closure are distinct.
    // Route only an explicitly hooked method through its own closure so
    // instance:Method(...) and instance.Method(instance, ...) agree.
    // Resolving a colon-call's bound method must not also invoke a user
    // __index hook: the VM's namecall dispatch never does that.
    TString* methodName = L->namecall;
    const int methodSlot = L->cachedslot;
    // The native index closure carries its own cache upvalues. Calling its
    // C entrypoint under a __namecall frame would supply the wrong upvalues.
    lua_pushlightuserdata(L, const_cast<char*>(&g_NativeInstanceIndexKey));
    lua_rawget(L, LUA_REGISTRYINDEX);
    lua_pushvalue(L, 1);
    lua_pushlstring(L, key.data(), key.size());
    // A missing method must be diagnosed by the native namecall body.
    // Letting the lookup raise here changes both the error's stack frame
    // and the behavior of error handlers that inspect the failing call.
    const int lookupStatus = lua_pcall(L, 2, 1, 0);
    L->namecall = methodName;
    L->cachedslot = methodSlot;
    if (lookupStatus != LUA_OK)
    {
        lua_pop(L, 1);
        return original_namecall(L);
    }
    if (lua_isfunction(L, -1))
    {
        Closure* method = clvalue(luaA_toobject(L, -1));
        bool isHooked = false;
        {
            std::shared_lock<std::shared_mutex> lk(Closures::HookRecordsMutex);
            isHooked = Closures::HookRecords.contains(method);
        }
        if (isHooked)
        {
            lua_insert(L, 1);
            luaD_callint(L, L->base, LUA_MULTRET, lua_isyieldable(L) != 0);
            return Closures::finish_yieldable_call(L);
        }
    }
    lua_pop(L, 1);
    return original_namecall(L);
}

static int namecall_cont(lua_State* L, int status)
{
    return module::core::environment::c_http::http_get_cont(L, status);
}

static std::unordered_map<Closure*, lua_CFunction> g_extraIndexOriginals;
static std::shared_mutex g_extraIndexMutex;

static int extra_index_hook(lua_State* L)
{
    sync_executor_tls_capabilities(L);

    Closure* cl = curr_func(L);
    lua_CFunction orig = nullptr;
    {
        std::shared_lock<std::shared_mutex> lk(g_extraIndexMutex);
        auto it = g_extraIndexOriginals.find(cl);
        if (it != g_extraIndexOriginals.end())
            orig = it->second;
    }

    if (!orig)
        return 0;

    if (!is_executor_state(L) || !lua_isstring(L, 2))
        return orig(L);

    size_t len = 0;
    const char* str = lua_tolstring(L, 2, &len);
    std::string scratch;
    std::string_view key = str ? sanitize_key_view(str, len, scratch) : std::string_view{};
    if (key.empty())
        return orig(L);

    const char* keyCStr = scratch.empty() ? key.data() : scratch.c_str();
    if (Reflection::try_push_overridden_property(L, 1, keyCStr))
        return 1;
    Reflection::ScopedScriptable scopedScriptable(L, 1, keyCStr);
    return orig(L);
}

void EnsureExtraIndexHook(lua_State* L, int udIndex)
{
    udIndex = lua_absindex(L, udIndex);
    if (!lua_getmetatable(L, udIndex))
        return;
    lua_rawgetfield(L, -1, "__index");
    if (lua_isfunction(L, -1))
    {
        Closure* idxCl = clvalue(luaA_toobject(L, -1));
        if (idxCl && idxCl->isC && idxCl->c.f != index_hook && idxCl->c.f != extra_index_hook)
        {
            std::unique_lock<std::shared_mutex> lk(g_extraIndexMutex);
            if (!g_extraIndexOriginals.contains(idxCl))
            {
                g_extraIndexOriginals[idxCl] = idxCl->c.f;
                idxCl->c.f = extra_index_hook;
            }
        }
    }
    lua_pop(L, 2);
}

bool IsInstanceNamecallFunction(lua_CFunction function)
{
    return function == namecall_hook || function == original_namecall;
}

void initialize_hooks(lua_State* L)
{
    int original_top = lua_gettop(L);

    lua_getglobal(L, "game");

    luaL_getmetafield(L, -1, "__index");
    if (lua_type(L, -1) == LUA_TFUNCTION)
    {
        Closure* index_closure = clvalue(luaA_toobject(L, -1));
        if (original_index == nullptr)
            original_index = index_closure->c.f;
        lua_pushlightuserdata(L, const_cast<char*>(&g_NativeInstanceIndexKey));
        lua_rawget(L, LUA_REGISTRYINDEX);
        if (!lua_isfunction(L, -1))
        {
            lua_pop(L, 1);
            Closure* native = Closures::clone_closure(L, index_closure);
            native->c.f = original_index;
            Closures::push_closure(L, native);
            lua_pushlightuserdata(L, const_cast<char*>(&g_NativeInstanceIndexKey));
            lua_insert(L, -2);
            lua_rawset(L, LUA_REGISTRYINDEX);
        }
        else
            lua_pop(L, 1);
        index_closure->c.f = index_hook;
    }
    lua_pop(L, 1);

    luaL_getmetafield(L, -1, "__newindex");
    if (lua_type(L, -1) == LUA_TFUNCTION)
    {
        Closure* newindex_closure = clvalue(luaA_toobject(L, -1));
        if (original_newindex == nullptr)
            original_newindex = newindex_closure->c.f;
        newindex_closure->c.f = newindex_hook;
    }
    lua_pop(L, 1);

    luaL_getmetafield(L, -1, "__namecall");
    if (lua_type(L, -1) == LUA_TFUNCTION)
    {
        Closure* namecall_closure = clvalue(luaA_toobject(L, -1));
        if (original_namecall == nullptr)
            original_namecall = namecall_closure->c.f;
        namecall_closure->c.f = namecall_hook;
        if (namecall_closure->c.cont == nullptr)
            namecall_closure->c.cont = namecall_cont;
    }
    lua_pop(L, 1);

    lua_settop(L, original_top);
}
