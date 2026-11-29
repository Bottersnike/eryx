#include <cstring>

#include "../runtime/lexception.hpp"
#include "module_api.h"

static const LuauModuleInfo INFO = {
    .abiVersion = 1,
    .luauVersion = LUAU_GIT_HASH,
    .entry = "luauopen_exception",
};
LUAU_MODULE_INFO()

int exception_new(lua_State* L) {
    luaL_checktype(L, 1, LUA_TSTRING);
    const char* message = lua_tostring(L, 1);
    LuaException* parent = eryx_get_exception(L, 2);

    LuaException* exception = eryx_exception_push_userdata(L);
    exception->type = ETYPE_USER;
    exception->message = message;

    if (parent) {
        exception->parent = eryx_copy_exception(parent);
    }

    // Traceback will be populated at the time we call error()

    return 1;
}

int exception_format(lua_State* L) {
    if (!eryx_get_exception(L, 1)) luaL_typeerror(L, 1, "Exception");
    bool useAnsi = luaL_optboolean(L, 2, false);
    lua_pushstring(L, eryx_format_exception(L, 1, useAnsi).c_str());
    return 1;
}

int exception_isInterrupt(lua_State* L) {
    LuaException* exception = eryx_get_exception(L, 1);
    lua_pushboolean(L, exception && strcmp(exception->type, "interrupt") == 0);
    return 1;
}

LUAU_MODULE_EXPORT int luauopen_exception(lua_State* L) {
    lua_newtable(L);
    lua_pushcfunction(L, exception_new, "new");
    lua_setfield(L, -2, "new");
    lua_pushcfunction(L, exception_format, "format");
    lua_setfield(L, -2, "format");
    lua_pushcfunction(L, exception_isInterrupt, "isInterrupt");
    lua_setfield(L, -2, "isInterrupt");
    eryx_exception_push_catch(L);
    lua_setfield(L, -2, "catch");

    lua_setreadonly(L, -1, true);
    return 1;
}
