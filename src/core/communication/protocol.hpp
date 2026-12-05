#pragma once

#include <cstdint>

enum class OpCode : uint8_t
{
    PING              = 0x01,

    EXECUTE           = 0x10,
    EXECUTE_ASYNC     = 0x11,
    EVAL              = 0x12,
    ABORT             = 0x13,

    SAVE_SCRIPT       = 0x20,
    LOAD_SCRIPT       = 0x21,
    LIST_SCRIPTS      = 0x22,
    DELETE_SCRIPT     = 0x23,
    SET_AUTOEXEC      = 0x24,
    GET_AUTOEXEC      = 0x25,
    CLEAR_AUTOEXEC    = 0x26,

    TESTUNC           = 0x30,
    TESTEXISTING      = 0x31,
    RUN_UNC_SUITE     = 0x32,
    TEST_CUSTOM       = 0x33,
    LISTFUNCS         = 0x34,
    DECOMPILE         = 0x35,

    GET_GLOBALS       = 0x40,
    GET_IDENTITY      = 0x41,
    GET_CACHE_STATS   = 0x42,

    HOOK_CLOSURE      = 0x50,
    UNHOOK_CLOSURE    = 0x51,
    LIST_HOOKS        = 0x52,

    RSPY_START        = 0x60,
    RSPY_STOP         = 0x61,
    RSPY_FLUSH        = 0x62,

    FIRE_REMOTE       = 0x70,
    FIRE_REMOTE_ALL   = 0x71,

    READ_WORKSPACE    = 0x80,
    READ_INSTANCE     = 0x81,
    READ_SCRIPTS      = 0x82,

    GET_LOGS          = 0x90,
};

namespace ResponseStatus
{
#pragma push_macro("ERROR")
#undef ERROR
    constexpr uint8_t OK    = 0x00;
    constexpr uint8_t ERROR = 0x01;
#pragma pop_macro("ERROR")
}
