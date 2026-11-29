#include "_wrapper_lib.hpp"

#include "../LuaLocation.hpp"
#include "../vfs.hpp"
#include "embedded_modules.h"
#include "lconfig.hpp"
#include "lexception.hpp"
#include "lunicode.hpp"
#include "userdata.hpp"

// Analysis headers (available because LuauShared links Luau.Analysis)
#include <algorithm>
#include <cctype>
#include <csignal>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "Luau/AstQuery.h"
#include "Luau/Autocomplete.h"
#include "Luau/AutocompleteTypes.h"
#include "Luau/BuiltinDefinitions.h"
#include "Luau/BytecodeUtils.h"
#include "Luau/Cancellation.h"
#include "Luau/Common.h"
#include "Luau/Config.h"
#include "Luau/Error.h"
#include "Luau/Frontend.h"
#include "Luau/ModuleResolver.h"
#include "Luau/Parser.h"
#include "Luau/PrettyPrinter.h"
#include "Luau/Scope.h"
#include "Luau/Symbol.h"
#include "Luau/ToString.h"
#include "Luau/Type.h"
#include "Luau/TypeAttach.h"
#include "Luau/TypePack.h"
#include "lprint.hpp"
#include "lrequire.hpp"
#include "lresolve.hpp"
#include "lua.h"
#ifndef ERYX_EMBED
extern "C" {
#endif
#include "lapi.h"
#include "ldebug.h"
#include "ldo.h"
#include "lfunc.h"
#include "lgc.h"
#include "lstate.h"
#ifndef ERYX_EMBED
}
#endif

// CLI args offset – default 1 (skip just the exe name)
static volatile std::sig_atomic_t g_process_interrupt_requested = 0;
static std::atomic<uv_async_t*> g_process_interrupt_async{ nullptr };
static std::atomic_bool g_interrupt_requested_hint{ false };
static std::atomic<unsigned int> g_runtime_interrupt_pending_count{ 0 };
static std::atomic<EryxRuntime*> g_process_interrupt_runtime{ nullptr };
static std::atomic<Luau::FrontendCancellationToken*> g_active_analysis_cancellation_token{
    nullptr
};

static void eryx_vm_interrupt_dispatch(lua_State* L, int gc);
static void eryx_runtime_arm_interrupt(EryxRuntime* rt);

ERYX_API void eryx_request_process_interrupt() {
    g_process_interrupt_requested = 1;
    g_interrupt_requested_hint.store(true, std::memory_order_relaxed);
    eryx_runtime_arm_interrupt(g_process_interrupt_runtime.load(std::memory_order_acquire));

    Luau::FrontendCancellationToken* token =
        g_active_analysis_cancellation_token.load(std::memory_order_acquire);
    if (token) {
        token->cancel();
    }

#ifdef _WIN32
    uv_async_t* async = g_process_interrupt_async.load(std::memory_order_acquire);
    if (async) {
        uv_async_send(async);
    }
#endif
}

static bool eryx_consume_process_interrupt() {
    if (!g_process_interrupt_requested) {
        return false;
    }

    g_process_interrupt_requested = 0;
    return true;
}

static void eryx_refresh_interrupt_requested_hint() {
    g_interrupt_requested_hint.store(
        g_process_interrupt_requested ||
            g_runtime_interrupt_pending_count.load(std::memory_order_relaxed) != 0,
        std::memory_order_relaxed);
}

static void eryx_runtime_arm_interrupt(EryxRuntime* rt) {
    if (!rt || !rt->GL) {
        return;
    }

    lua_Callbacks* callbacks = lua_callbacks(rt->GL);
    if (!callbacks->interrupt) {
        callbacks->interrupt = eryx_vm_interrupt_dispatch;
    }
}

ERYX_API void eryx_runtime_disarm_interrupt(EryxRuntime* rt) {
    if (!rt || !rt->GL) {
        return;
    }

    if (g_process_interrupt_requested || rt->interruptRequested.load(std::memory_order_relaxed) ||
        rt->vmInterruptAlwaysArmed) {
        return;
    }

    lua_Callbacks* callbacks = lua_callbacks(rt->GL);
    if (callbacks->interrupt == eryx_vm_interrupt_dispatch) {
        callbacks->interrupt = nullptr;
    }
}

ERYX_API void eryx_runtime_set_vm_interrupt_callback(EryxRuntime* rt, EryxVmInterruptCallback cb,
                                                     void* ctx, bool alwaysArmed) {
    if (!rt || !rt->GL) {
        return;
    }

    rt->vmInterruptCallback = cb;
    rt->vmInterruptContext = ctx;
    rt->vmInterruptAlwaysArmed = cb && alwaysArmed;

    if (rt->vmInterruptAlwaysArmed) {
        eryx_runtime_arm_interrupt(rt);
    } else {
        eryx_runtime_disarm_interrupt(rt);
    }
}

static void eryx_request_runtime_interrupt(EryxRuntime* rt) {
    if (!rt) {
        return;
    }

    bool expected = false;
    if (rt->interruptRequested.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        g_runtime_interrupt_pending_count.fetch_add(1, std::memory_order_relaxed);
        g_interrupt_requested_hint.store(true, std::memory_order_relaxed);
        eryx_runtime_arm_interrupt(rt);
    }
}

static bool eryx_consume_requested_runtime_interrupt(EryxRuntime* rt) {
    if (!rt || !rt->interruptRequested.exchange(false, std::memory_order_acq_rel)) {
        return false;
    }

    g_runtime_interrupt_pending_count.fetch_sub(1, std::memory_order_relaxed);
    return true;
}

static bool eryx_consume_runtime_interrupt(lua_State* L) {
    if (!L) {
        return false;
    }

    EryxRuntime* rt = (EryxRuntime*)lua_getthreaddata(lua_mainthread(L));
    if (eryx_consume_process_interrupt()) {
        eryx_consume_requested_runtime_interrupt(rt);
        eryx_refresh_interrupt_requested_hint();
        return true;
    }

    bool consumed = eryx_consume_requested_runtime_interrupt(rt);
    eryx_refresh_interrupt_requested_hint();
    return consumed;
}

static void eryx_vm_interrupt_dispatch(lua_State* L, int gc) {
    if (gc >= 0) {
        return;
    }

    EryxRuntime* rt = (EryxRuntime*)lua_getthreaddata(lua_mainthread(L));

    if (g_interrupt_requested_hint.load(std::memory_order_relaxed) &&
        eryx_consume_runtime_interrupt(L)) {
        eryx_runtime_disarm_interrupt(rt);
        eryx_exception_push_keyboard_interrupt(L);
        lua_error(L);
    }

    if (rt && rt->vmInterruptCallback) {
        rt->vmInterruptCallback(L, gc, rt->vmInterruptContext);
        eryx_runtime_disarm_interrupt(rt);
        return;
    }

    eryx_runtime_disarm_interrupt(rt);
}

ERYX_API bool lua_codegen_isSupported() { return Luau::CodeGen::isSupported(); }
ERYX_API void lua_codegen_create(lua_State* L) { Luau::CodeGen::create(L); }
ERYX_API Luau::CodeGen::CodeGenCompilationResult lua_codegen_compile(
    lua_State* L, int idx, unsigned int flags, Luau::CodeGen::CompilationStats* stats) {
    Luau::CodeGen::CompilationResult res = Luau::CodeGen::compile(L, idx, flags, stats);

    return res.result;
}

static Proto* eryx_debug_lua_proto_for_frame(lua_State* L, int frameLevel) {
    if (!L || frameLevel < 0 || unsigned(frameLevel) >= unsigned(L->ci - L->base_ci)) {
        return nullptr;
    }

    CallInfo* ci = L->ci - frameLevel;
    if (!isLua(ci) || (ci->flags & LUA_CALLINFO_NATIVE)) {
        return nullptr;
    }

    return ci_func(ci)->l.p;
}

static int eryx_debug_currentpc_for_frame(lua_State* L, int frameLevel) {
    Proto* proto = eryx_debug_lua_proto_for_frame(L, frameLevel);
    if (!proto) {
        return 0;
    }

    CallInfo* ci = L->ci - frameLevel;
    return pcRel(ci->savedpc, proto);
}

ERYX_API int eryx_debug_currentpc(lua_State* L, int frameLevel) {
    return eryx_debug_currentpc_for_frame(L, frameLevel);
}

ERYX_API int eryx_debug_current_instructionpc(lua_State* L, int frameLevel) {
    Proto* proto = eryx_debug_lua_proto_for_frame(L, frameLevel);
    if (!proto) {
        return 0;
    }

    int rawPc = eryx_debug_currentpc_for_frame(L, frameLevel);
    if (rawPc > 0) {
        rawPc--;
    }

    int instructionPc = 0;
    for (int pc = 0; pc < proto->sizecode && pc < rawPc;) {
        LuauOpcode op = LuauOpcode(LUAU_INSN_OP(proto->code[pc]));
        int length = Luau::getOpLength(op);
        if (pc + length > rawPc) {
            break;
        }

        pc += length;
        instructionPc++;
    }

    return instructionPc;
}

ERYX_API bool eryx_debug_begin_paused_state(lua_State* L, EryxDebugPausedState* state) {
    if (!L || !state || !L->ci) {
        return false;
    }

    state->status = L->status;
    state->baseOffset = ptrdiff_t((char*)L->base - (char*)L->stack);
    state->ciTopOffset = ptrdiff_t((char*)L->ci->top - (char*)L->stack);
    state->active = false;

    if (L->status == LUA_YIELD || L->status == LUA_BREAK) {
        L->status = LUA_OK;
        L->base = L->ci->base;
        luaD_checkstack(L, LUA_MINSTACK);
        L->ci->top = L->top + LUA_MINSTACK;
        state->active = true;
    }

    return true;
}

ERYX_API void eryx_debug_end_paused_state(lua_State* L, const EryxDebugPausedState* state) {
    if (!L || !state || !state->active) {
        return;
    }

    L->status = cast_byte(state->status);
    L->base = (TValue*)((char*)L->stack + state->baseOffset);
    L->ci->top = (TValue*)((char*)L->stack + state->ciTopOffset);
}

static void thread_bytecode_write_byte(std::string& data, uint8_t value) {
    data.push_back(char(value));
}

static void thread_bytecode_write_int(std::string& data, int value) {
    data.append(reinterpret_cast<const char*>(&value), sizeof(value));
}

static void thread_bytecode_write_float(std::string& data, float value) {
    data.append(reinterpret_cast<const char*>(&value), sizeof(value));
}

static void thread_bytecode_write_double(std::string& data, double value) {
    data.append(reinterpret_cast<const char*>(&value), sizeof(value));
}

static void thread_bytecode_write_varint(std::string& data, uint64_t value) {
    do {
        thread_bytecode_write_byte(data, uint8_t((value & 127) | ((value > 127) << 7)));
        value >>= 7;
    } while (value);
}

static std::string thread_entry_chunk_name_from_proto_source(const char* source) {
    if (!source || !*source) {
        return "=(thread)";
    }

    std::string chunkName(source);
    if (chunkName[0] == '@' || chunkName[0] == '=') {
        return chunkName;
    }

    if (chunkName.rfind(CHUNK_PREFIX_VFS, 0) == 0 || chunkName.rfind(CHUNK_PREFIX_ERYX, 0) == 0) {
        return chunkName;
    }

    return "@" + chunkName;
}

static void thread_bytecode_collect_protos(Proto* proto, std::vector<Proto*>& protos,
                                           std::unordered_map<Proto*, uint32_t>& protoIds) {
    if (!proto || protoIds.contains(proto)) {
        return;
    }

    for (int i = 0; i < proto->sizep; ++i) {
        thread_bytecode_collect_protos(proto->p[i], protos, protoIds);
    }

    protoIds[proto] = uint32_t(protos.size());
    protos.push_back(proto);
}

static uint32_t thread_bytecode_string_id(TString* value, std::vector<TString*>& strings,
                                          std::unordered_map<TString*, uint32_t>& stringIds) {
    if (!value) {
        return 0;
    }

    if (auto it = stringIds.find(value); it != stringIds.end()) {
        return it->second;
    }

    uint32_t id = uint32_t(strings.size()) + 1;
    strings.push_back(value);
    stringIds[value] = id;
    return id;
}

static void thread_bytecode_collect_strings_from_proto(
    Proto* proto, std::vector<TString*>& strings,
    std::unordered_map<TString*, uint32_t>& stringIds) {
    if (!proto) {
        return;
    }

    thread_bytecode_string_id(proto->debugname, strings, stringIds);

    for (int i = 0; i < proto->sizek; ++i) {
        if (ttisstring(&proto->k[i])) {
            thread_bytecode_string_id(tsvalue(&proto->k[i]), strings, stringIds);
        }
    }

    for (int i = 0; i < proto->sizelocvars; ++i) {
        thread_bytecode_string_id(proto->locvars[i].varname, strings, stringIds);
    }

    for (int i = 0; i < proto->sizeupvalues; ++i) {
        thread_bytecode_string_id(proto->upvalues[i], strings, stringIds);
    }
}

static int thread_bytecode_find_constant_index(const Proto* proto, const TValue* value) {
    for (int i = 0; i < proto->sizek; ++i) {
        if (luaO_rawequalObj(&proto->k[i], value)) {
            return i;
        }
    }

    return -1;
}

static void thread_bytecode_scan_import_constants(
    const Proto* proto, std::unordered_map<int, uint32_t>& importConstants, std::string& error) {
    for (int pc = 0; pc < proto->sizecode;) {
        LuauOpcode op = LuauOpcode(LUAU_INSN_OP(proto->code[pc]));
        int length = Luau::getOpLength(op);

        if (op == LOP_GETIMPORT) {
            if (pc + 1 >= proto->sizecode) {
                error = "thread entry bytecode is malformed: truncated GETIMPORT";
                return;
            }

            int constantIndex = LUAU_INSN_D(proto->code[pc]);
            uint32_t importId = proto->code[pc + 1];

            if (auto it = importConstants.find(constantIndex);
                it != importConstants.end() && it->second != importId) {
                error =
                    "thread entry bytecode is malformed: import constant reused with different ids";
                return;
            }

            importConstants[constantIndex] = importId;
        }

        pc += length;
    }
}

struct ThreadSerializedTableField {
    int keyIndex = -1;
    int valueIndex = -1;
    bool hasConstantValue = false;
};

static bool thread_bytecode_write_table_constant(lua_State* L, const Proto* proto,
                                                 const TValue* tableValue, std::string& data,
                                                 std::string& error) {
    luaA_pushvalue(L, tableValue);
    int tableIndex = lua_absindex(L, -1);

    lua_pushnil(L);

    std::vector<ThreadSerializedTableField> fields;
    bool hasConstantValues = false;

    while (lua_next(L, tableIndex) != 0) {
        const TValue* key = luaA_toobject(L, -2);
        const TValue* value = luaA_toobject(L, -1);

        ThreadSerializedTableField field;
        field.keyIndex = thread_bytecode_find_constant_index(proto, key);
        if (field.keyIndex < 0) {
            error = "thread entry function uses a table template with a non-constant key";
            lua_pop(L, 3);
            return false;
        }

        if (ttisnil(value)) {
            field.valueIndex = thread_bytecode_find_constant_index(proto, value);
            if (field.valueIndex < 0) {
                error =
                    "thread entry function uses a table template with an unsupported nil constant";
                lua_pop(L, 3);
                return false;
            }
            field.hasConstantValue = true;
            hasConstantValues = true;
        } else {
            int valueIndex = thread_bytecode_find_constant_index(proto, value);
            if (valueIndex >= 0) {
                field.valueIndex = valueIndex;
                field.hasConstantValue = true;
                hasConstantValues = true;
            } else if (!(ttisnumber(value) && nvalue(value) == 0.0)) {
                error = "thread entry function uses a table template with a non-constant value";
                lua_pop(L, 3);
                return false;
            }
        }

        fields.push_back(field);
        lua_pop(L, 1);
    }

    lua_pop(L, 1);

    std::sort(fields.begin(), fields.end(),
              [](const ThreadSerializedTableField& lhs, const ThreadSerializedTableField& rhs) {
                  return lhs.keyIndex < rhs.keyIndex;
              });

    if (hasConstantValues) {
        thread_bytecode_write_byte(data, LBC_CONSTANT_TABLE_WITH_CONSTANTS);
        thread_bytecode_write_varint(data, uint32_t(fields.size()));
        for (const ThreadSerializedTableField& field : fields) {
            thread_bytecode_write_varint(data, uint32_t(field.keyIndex));
            thread_bytecode_write_int(data, field.hasConstantValue ? field.valueIndex : -1);
        }
    } else {
        thread_bytecode_write_byte(data, LBC_CONSTANT_TABLE);
        thread_bytecode_write_varint(data, uint32_t(fields.size()));
        for (const ThreadSerializedTableField& field : fields) {
            thread_bytecode_write_varint(data, uint32_t(field.keyIndex));
        }
    }

    return true;
}

static bool thread_bytecode_write_constant(lua_State* L, const Proto* proto, int constantIndex,
                                           const TValue* value,
                                           const std::unordered_map<int, uint32_t>& importConstants,
                                           const std::unordered_map<Proto*, uint32_t>& protoIds,
                                           const std::unordered_map<TString*, uint32_t>& stringIds,
                                           std::string& data, std::string& error) {
    if (auto it = importConstants.find(constantIndex); it != importConstants.end()) {
        thread_bytecode_write_byte(data, LBC_CONSTANT_IMPORT);
        thread_bytecode_write_int(data, int(it->second));
        return true;
    }

    if (ttisnil(value)) {
        thread_bytecode_write_byte(data, LBC_CONSTANT_NIL);
        return true;
    }

    if (ttisboolean(value)) {
        thread_bytecode_write_byte(data, LBC_CONSTANT_BOOLEAN);
        thread_bytecode_write_byte(data, uint8_t(bvalue(value)));
        return true;
    }

    if (ttisnumber(value)) {
        thread_bytecode_write_byte(data, LBC_CONSTANT_NUMBER);
        thread_bytecode_write_double(data, nvalue(value));
        return true;
    }

    if (ttisinteger(value)) {
        int64_t integerValue = lvalue(value);
        thread_bytecode_write_byte(data, LBC_CONSTANT_INTEGER);
        if (integerValue < 0) {
            thread_bytecode_write_byte(data, 1);
            thread_bytecode_write_varint(data, ~uint64_t(integerValue) + 1);
        } else {
            thread_bytecode_write_byte(data, 0);
            thread_bytecode_write_varint(data, uint64_t(integerValue));
        }
        return true;
    }

    if (ttisvector(value)) {
        const float* vectorValue = vvalue(value);
        thread_bytecode_write_byte(data, LBC_CONSTANT_VECTOR);
        thread_bytecode_write_float(data, vectorValue[0]);
        thread_bytecode_write_float(data, vectorValue[1]);
        thread_bytecode_write_float(data, vectorValue[2]);
#if LUA_VECTOR_SIZE == 4
        thread_bytecode_write_float(data, vectorValue[3]);
#else
        thread_bytecode_write_float(data, float(value->extra[0]));
#endif
        return true;
    }

    if (ttisstring(value)) {
        auto it = stringIds.find(tsvalue(value));
        LUAU_ASSERT(it != stringIds.end());
        thread_bytecode_write_byte(data, LBC_CONSTANT_STRING);
        thread_bytecode_write_varint(data, it->second);
        return true;
    }

    if (ttistable(value)) {
        return thread_bytecode_write_table_constant(L, proto, value, data, error);
    }

    if (ttisfunction(value)) {
        Closure* constantClosure = clvalue(value);
        if (!constantClosure || constantClosure->isC) {
            error = "thread entry function uses an unsupported C closure constant";
            return false;
        }

        auto it = protoIds.find(constantClosure->l.p);
        if (it == protoIds.end()) {
            error = "thread entry function uses a closure constant outside its proto graph";
            return false;
        }

        thread_bytecode_write_byte(data, LBC_CONSTANT_CLOSURE);
        thread_bytecode_write_varint(data, it->second);
        return true;
    }

    error = "thread entry function uses an unsupported runtime constant type";
    return false;
}

static bool thread_bytecode_write_proto(lua_State* L, const Proto* proto,
                                        const std::unordered_map<Proto*, uint32_t>& protoIds,
                                        const std::unordered_map<TString*, uint32_t>& stringIds,
                                        std::string& data, std::string& error) {
    std::unordered_map<int, uint32_t> importConstants;
    thread_bytecode_scan_import_constants(proto, importConstants, error);
    if (!error.empty()) {
        return false;
    }

    thread_bytecode_write_byte(data, proto->maxstacksize);
    thread_bytecode_write_byte(data, proto->numparams);
    thread_bytecode_write_byte(data, proto->nups);
    thread_bytecode_write_byte(data, proto->is_vararg);
    thread_bytecode_write_byte(data, proto->flags);

    thread_bytecode_write_varint(data, uint32_t(proto->sizetypeinfo));
    if (proto->sizetypeinfo > 0 && proto->typeinfo) {
        data.append(reinterpret_cast<const char*>(proto->typeinfo), proto->sizetypeinfo);
    }

    thread_bytecode_write_varint(data, uint32_t(proto->sizecode));
    for (int i = 0; i < proto->sizecode; ++i) {
        thread_bytecode_write_int(data, int(proto->code[i]));
    }

    thread_bytecode_write_varint(data, uint32_t(proto->sizek));
    for (int i = 0; i < proto->sizek; ++i) {
        if (!thread_bytecode_write_constant(L, proto, i, &proto->k[i], importConstants, protoIds,
                                            stringIds, data, error)) {
            return false;
        }
    }

    thread_bytecode_write_varint(data, uint32_t(proto->sizep));
    for (int i = 0; i < proto->sizep; ++i) {
        auto it = protoIds.find(proto->p[i]);
        if (it == protoIds.end()) {
            error = "thread entry function proto graph is malformed";
            return false;
        }
        thread_bytecode_write_varint(data, it->second);
    }

    thread_bytecode_write_varint(data, uint32_t(std::max(proto->linedefined, 0)));
    uint32_t debugName = 0;
    if (proto->debugname) {
        auto it = stringIds.find(proto->debugname);
        LUAU_ASSERT(it != stringIds.end());
        debugName = it->second;
    }
    thread_bytecode_write_varint(data, debugName);

    if (proto->lineinfo && proto->abslineinfo && proto->sizecode > 0) {
        thread_bytecode_write_byte(data, 1);
        thread_bytecode_write_byte(data, uint8_t(proto->linegaplog2));

        uint8_t lastOffset = 0;
        for (int i = 0; i < proto->sizecode; ++i) {
            uint8_t offset = proto->lineinfo[i];
            thread_bytecode_write_byte(data, uint8_t(offset - lastOffset));
            lastOffset = offset;
        }

        int intervals = ((proto->sizecode - 1) >> proto->linegaplog2) + 1;
        int lastLine = 0;
        for (int i = 0; i < intervals; ++i) {
            thread_bytecode_write_int(data, proto->abslineinfo[i] - lastLine);
            lastLine = proto->abslineinfo[i];
        }
    } else {
        thread_bytecode_write_byte(data, 0);
    }

    bool hasDebugInfo = proto->sizelocvars > 0 || proto->sizeupvalues > 0;
    if (hasDebugInfo) {
        thread_bytecode_write_byte(data, 1);

        thread_bytecode_write_varint(data, uint32_t(proto->sizelocvars));
        for (int i = 0; i < proto->sizelocvars; ++i) {
            auto it = stringIds.find(proto->locvars[i].varname);
            LUAU_ASSERT(it != stringIds.end());
            thread_bytecode_write_varint(data, it->second);
            thread_bytecode_write_varint(data, uint32_t(proto->locvars[i].startpc));
            thread_bytecode_write_varint(data, uint32_t(proto->locvars[i].endpc));
            thread_bytecode_write_byte(data, proto->locvars[i].reg);
        }

        thread_bytecode_write_varint(data, uint32_t(proto->sizeupvalues));
        for (int i = 0; i < proto->sizeupvalues; ++i) {
            auto it = stringIds.find(proto->upvalues[i]);
            LUAU_ASSERT(it != stringIds.end());
            thread_bytecode_write_varint(data, it->second);
        }
    } else {
        thread_bytecode_write_byte(data, 0);
    }

    return true;
}

ERYX_API bool eryx_prepare_thread_entry_function(lua_State* L, int idx, std::string& bytecode,
                                                 std::string& chunkName, std::string& error) {
    bytecode.clear();
    chunkName.clear();
    error.clear();

    const TValue* object = luaA_toobject(L, idx);
    if (!object || !ttisfunction(object)) {
        error = "thread entry must be a function";
        return false;
    }

    Closure* closure = clvalue(object);
    if (!closure || closure->isC) {
        error = "thread entry must be a Luau function";
        return false;
    }

    if (closure->nupvalues != 0) {
        error = "thread entry function must not capture upvalues";
        return false;
    }

    Proto* proto = closure->l.p;
    if (!proto) {
        error = "thread entry function is missing prototype information";
        return false;
    }

    chunkName =
        thread_entry_chunk_name_from_proto_source(proto->source ? getstr(proto->source) : nullptr);

    std::vector<Proto*> protos;
    std::unordered_map<Proto*, uint32_t> protoIds;
    thread_bytecode_collect_protos(proto, protos, protoIds);

    std::vector<TString*> strings;
    std::unordered_map<TString*, uint32_t> stringIds;
    for (Proto* current : protos) {
        thread_bytecode_collect_strings_from_proto(current, strings, stringIds);
    }

    thread_bytecode_write_byte(bytecode, LBC_VERSION_TARGET);
    thread_bytecode_write_byte(bytecode, LBC_TYPE_VERSION_TARGET);

    thread_bytecode_write_varint(bytecode, uint32_t(strings.size()));
    for (TString* stringValue : strings) {
        thread_bytecode_write_varint(bytecode, stringValue->len);
        bytecode.append(getstr(stringValue), stringValue->len);
    }

    // No userdata type-name remapping entries. If the captured typeinfo refers to
    // tagged userdata names, the child runtime will conservatively remap them to
    // generic userdata, which is sufficient for execution.
    thread_bytecode_write_byte(bytecode, 0);

    thread_bytecode_write_varint(bytecode, uint32_t(protos.size()));
    for (Proto* current : protos) {
        if (!thread_bytecode_write_proto(L, current, protoIds, stringIds, bytecode, error)) {
            bytecode.clear();
            chunkName.clear();
            return false;
        }
    }

    thread_bytecode_write_varint(bytecode, protoIds.at(proto));
    return true;
}

ERYX_API int eryx_debug_register_count(lua_State* L, int frameLevel) {
    Proto* proto = eryx_debug_lua_proto_for_frame(L, frameLevel);
    return proto ? proto->maxstacksize : 0;
}

ERYX_API int eryx_debug_get_register(lua_State* L, int frameLevel, int reg) {
    Proto* proto = eryx_debug_lua_proto_for_frame(L, frameLevel);
    if (!proto || reg < 0 || reg >= proto->maxstacksize) {
        return 0;
    }

    CallInfo* ci = L->ci - frameLevel;
    if (ci->base + reg >= ci->top) {
        lua_pushnil(L);
        return 1;
    }

    luaC_threadbarrier(L);
    luaA_pushvalue(L, ci->base + reg);
    return 1;
}

ERYX_API const char* eryx_debug_get_register_local_name(lua_State* L, int frameLevel, int reg) {
    Proto* proto = eryx_debug_lua_proto_for_frame(L, frameLevel);
    if (!proto || reg < 0 || reg >= proto->maxstacksize) {
        return nullptr;
    }

    const LocVar* var = luaF_findlocal(proto, reg, eryx_debug_currentpc_for_frame(L, frameLevel));
    return var && var->varname ? getstr(var->varname) : nullptr;
}

ERYX_API void eryx_register_interrupt_callback(EryxRuntime* rt, EryxInterruptCallback cb,
                                               void* ctx) {
    if (!rt || !cb) return;
    rt->interruptCallbacks.emplace_back(cb, ctx);
}
ERYX_API void eryx_unregister_interrupt_callback(EryxRuntime* rt, EryxInterruptCallback cb,
                                                 void* ctx) {
    if (!rt) return;
    for (auto it = rt->interruptCallbacks.begin(); it != rt->interruptCallbacks.end(); ++it) {
        if (it->first == cb && it->second == ctx) {
            rt->interruptCallbacks.erase(it);
            break;
        }
    }
}

ERYX_API int eryx_pcall(lua_State* L, int nargs, int nresults, int errfunc) {
    int status = lua_pcall(L, nargs, nresults, errfunc);
    if (status != LUA_OK) {
        eryx_coerce_to_exception(L);
    }
    return status;
}

static void eryx_close_timer_handle(uv_timer_t* timer) {
    if (!timer || uv_is_closing((uv_handle_t*)timer)) return;

    uv_timer_stop(timer);
    uv_close((uv_handle_t*)timer, [](uv_handle_t* h) {
        ::operator delete(h->data);
        delete (uv_timer_t*)h;
    });
}

static void eryx_close_signal_handle(uv_signal_t* sigint) {
    if (!sigint || uv_is_closing((uv_handle_t*)sigint)) return;

    uv_close((uv_handle_t*)sigint, [](uv_handle_t* h) { delete (uv_signal_t*)h; });
}

static void eryx_close_async_handle(uv_async_t* async) {
    if (!async || uv_is_closing((uv_handle_t*)async)) return;

    uv_close((uv_handle_t*)async, [](uv_handle_t* h) { delete (uv_async_t*)h; });
}

ERYX_API EryxRuntime* eryx_setup_runtime(uv_loop_t* loop, lua_State* GL) {
    EryxRuntime* rt = new EryxRuntime;
    rt->GL = GL;
    rt->loop = loop;
    rt->sigint = nullptr;
    rt->interruptAsync = nullptr;
    rt->interruptRequested.store(false);
    rt->vmInterruptCallback = nullptr;
    rt->vmInterruptContext = nullptr;
    rt->vmInterruptAlwaysArmed = false;
    lua_callbacks(GL)->interrupt = nullptr;
    rt->previousProcessInterruptRuntime =
        g_process_interrupt_runtime.exchange(rt, std::memory_order_acq_rel);

    if (loop) {
        uv_async_t* async = new uv_async_t;
        if (uv_async_init(loop, async, [](uv_async_t* handle) {
                EryxRuntime* rt = (EryxRuntime*)handle->data;
                if (!rt) {
                    return;
                }
                eryx_interrupt_runtime(rt);
            }) == 0) {
            async->data = rt;
            uv_unref((uv_handle_t*)async);
            rt->interruptAsync = async;
            g_process_interrupt_async.store(async, std::memory_order_release);
        } else {
            delete async;
        }
    }

    return rt;
}
ERYX_API void eryx_push_thread(EryxRuntime* rt, int ref, int nargs, bool inError) {
    rt->threads.push_back({ ref, nargs, inError });
}
ERYX_API EryxThreadInfo eryx_pop_thread(EryxRuntime* rt) {
    EryxThreadInfo thread = rt->threads.front();
    rt->threads.pop_front();
    return thread;
}
ERYX_API bool eryx_cancel_thread(EryxRuntime* rt, lua_State* GL, lua_State* target) {
    // Check pending timers
    for (auto it = rt->pendingTimers.begin(); it != rt->pendingTimers.end(); ++it) {
        lua_getref(GL, it->first);
        lua_State* th = lua_tothread(GL, -1);
        lua_pop(GL, 1);
        if (th == target) {
            eryx_close_timer_handle(it->second);
            lua_unref(GL, it->first);
            rt->pendingTimers.erase(it);
            return true;
        }
    }
    // Check deferred queue
    for (auto it = rt->threads.begin(); it != rt->threads.end(); ++it) {
        lua_getref(GL, it->threadRef);
        lua_State* th = lua_tothread(GL, -1);
        lua_pop(GL, 1);
        if (th == target) {
            lua_unref(GL, it->threadRef);
            rt->threads.erase(it);
            return true;
        }
    }
    return false;
}

ERYX_API void eryx_interrupt_runtime(EryxRuntime* rt) {
    if (!rt) return;

    eryx_request_runtime_interrupt(rt);
    if (Luau::FrontendCancellationToken* token =
            g_active_analysis_cancellation_token.load(std::memory_order_acquire)) {
        token->cancel();
    }

    // Stop and close any pending timers, and queue their threads with an error
    for (auto it = rt->pendingTimers.begin(); it != rt->pendingTimers.end();) {
        int ref = it->first;
        uv_timer_t* timer = it->second;
        it = rt->pendingTimers.erase(it);

        // Push an error string onto the target thread so lua_resumeerror can use it
        lua_getref(rt->GL, ref);
        lua_State* TL = lua_tothread(rt->GL, -1);
        lua_pop(rt->GL, 1);
        if (TL) {
            eryx_exception_push_keyboard_interrupt(TL);
        }

        // Queue the thread with inError = true and 1 arg (the error)
        eryx_push_thread(rt, ref, 1, true);

        eryx_close_timer_handle(timer);
    }

    // Interrupt pending socket operations (poll-based)
    // Call any registered interrupt callbacks (module-specific cleanup)
    auto callbacks = rt->interruptCallbacks;  // copy to avoid mutation during iteration
    for (auto& cb : callbacks) {
        if (cb.first) cb.first(rt, cb.second);
    }

    // Mark already-deferred threads as in-error and push an error onto their stacks
    for (auto& ti : rt->threads) {
        lua_getref(rt->GL, ti.threadRef);
        lua_State* TL = lua_tothread(rt->GL, -1);
        lua_pop(rt->GL, 1);
        if (TL) {
            eryx_exception_push_keyboard_interrupt(TL);
            ti.nargs = 1;
            ti.inError = true;
        }
    }

    // Stop the loop so uv_loop_alive may return false
    if (rt->loop) uv_stop(rt->loop);

    // Close signal handle if we own one
    if (rt->sigint) {
        eryx_close_signal_handle(rt->sigint);
        rt->sigint = nullptr;
    }
}

ERYX_API void eryx_shutdown_runtime(EryxRuntime* rt) {
    if (!rt) return;

    eryx_consume_requested_runtime_interrupt(rt);
    eryx_runtime_disarm_interrupt(rt);

    auto callbacks = rt->interruptCallbacks;
    for (auto& cb : callbacks) {
        if (cb.first) cb.first(rt, cb.second);
    }

    for (auto it = rt->pendingTimers.begin(); it != rt->pendingTimers.end(); ++it) {
        if (rt->GL) {
            lua_unref(rt->GL, it->first);
        }
        eryx_close_timer_handle(it->second);
    }
    rt->pendingTimers.clear();

    if (rt->GL) {
        for (const EryxThreadInfo& thread : rt->threads) {
            lua_unref(rt->GL, thread.threadRef);
        }
    }
    rt->threads.clear();

    if (rt->sigint) {
        eryx_close_signal_handle(rt->sigint);
        rt->sigint = nullptr;
    }

    if (rt->interruptAsync) {
        uv_async_t* expected = rt->interruptAsync;
        g_process_interrupt_async.compare_exchange_strong(expected, nullptr,
                                                          std::memory_order_acq_rel);
        rt->interruptAsync->data = nullptr;
        eryx_close_async_handle(rt->interruptAsync);
        rt->interruptAsync = nullptr;
    }

    EryxRuntime* expectedRuntime = rt;
    g_process_interrupt_runtime.compare_exchange_strong(
        expectedRuntime, rt->previousProcessInterruptRuntime, std::memory_order_acq_rel);
    rt->previousProcessInterruptRuntime = nullptr;
}

static void analysis_push_position(lua_State* L, const Luau::Position& pos) {
    lua_createtable(L, 0, 2);
    lua_pushinteger(L, pos.line + 1);
    lua_setfield(L, -2, "line");
    lua_pushinteger(L, pos.column + 1);
    lua_setfield(L, -2, "column");
}
static void analysis_push_location(lua_State* L, const Luau::Location& loc) {
    eryx_lua_push_location(L, loc);
}

static Luau::ToStringOptions analysis_type_to_string_options() {
    Luau::ToStringOptions o;
    o.exhaustive = false;
    o.useLineBreaks = false;
    o.functionTypeArguments = true;
    o.ignoreSyntheticName = true;
    return o;
}

static bool analysis_set_fastflag_bool(const char* name, bool value) {
    for (Luau::FValue<bool>* flag = Luau::FValue<bool>::list; flag; flag = flag->next) {
        if (flag->name && strcmp(flag->name, name) == 0) {
            flag->value = value;
            return true;
        }
    }
    return false;
}

static bool analysis_set_fastint(const char* name, int value) {
    for (Luau::FValue<int>* flag = Luau::FValue<int>::list; flag; flag = flag->next) {
        if (flag->name && strcmp(flag->name, name) == 0) {
            flag->value = value;
            return true;
        }
    }
    return false;
}

static void analysis_apply_new_solver_flags() {
    // Ensure explicit new-solver selection isn't overridden by defaults.
    analysis_set_fastflag_bool("LuauSolverV2", true);
    analysis_set_fastflag_bool("DebugLuauForceOldSolver", false);

    // Type-function stability knobs used by upstream in new-solver scenarios.
    analysis_set_fastflag_bool("LuauTypeFunctionsCaptureNestedInstances", true);
    analysis_set_fastflag_bool("LuauBuiltinTypeFunctionsUseNewOverloadResolution", true);
    analysis_set_fastflag_bool("LuauOverloadGetsInstantiated", true);
    analysis_set_fastflag_bool("LuauReplacerRespectsReboundGenerics", true);
    analysis_set_fastflag_bool("LuauUnifyWithSubtyping2", true);
    analysis_set_fastflag_bool("LuauFollowGenericBeforeCheckingIfMapped", true);

    // Guard against runaway recursive type traversals in cyclic setmetatable<> graphs.
    analysis_set_fastint("LuauVisitRecursionLimit", 200);
    analysis_set_fastint("LuauSolverRecursionLimit", 300);
    analysis_set_fastint("LuauSubtypingRecursionLimit", 64);
    analysis_set_fastint("LuauSubtypingIterationLimit", 1500);
}

struct AnalysisCancellationScope {
    std::shared_ptr<Luau::FrontendCancellationToken> token;
    Luau::FrontendCancellationToken* previous = nullptr;

    AnalysisCancellationScope() : token(std::make_shared<Luau::FrontendCancellationToken>()) {
        token->cancelled.store(false);
        previous =
            g_active_analysis_cancellation_token.exchange(token.get(), std::memory_order_acq_rel);
        if (g_process_interrupt_requested) {
            token->cancel();
        }
    }

    ~AnalysisCancellationScope() { reset(); }

    void reset() {
        if (!token) return;

        Luau::FrontendCancellationToken* expected = token.get();
        if (!g_active_analysis_cancellation_token.compare_exchange_strong(
                expected, previous, std::memory_order_acq_rel, std::memory_order_acquire)) {
            g_active_analysis_cancellation_token.store(previous, std::memory_order_release);
        }
        token.reset();
        previous = nullptr;
    }

    void apply(Luau::FrontendOptions& options) const { options.cancellationToken = token; }
    bool requested() const { return token && token->requested(); }
};

static void analysis_throw_if_cancelled(lua_State* L, AnalysisCancellationScope& cancellation) {
    if (!cancellation.requested()) return;

    (void)eryx_consume_runtime_interrupt(L);
    cancellation.reset();
    eryx_exception_push_keyboard_interrupt(L);
    lua_error(L);
}

static void analysis_push_internal_error(lua_State* L, const char* message) {
    lua_createtable(L, 0, 3);
    lua_pushstring(L, message);
    lua_setfield(L, -2, "message");
    analysis_push_location(L, Luau::Location{ { 0, 0 }, { 0, 0 } });
    lua_setfield(L, -2, "location");
    lua_pushstring(L, "InternalError");
    lua_setfield(L, -2, "category");
}

static bool analysis_safe_check(Luau::Frontend& frontend, const char* mainModule,
                                Luau::CheckResult& out, std::string& crashMessage) {
    try {
        out = frontend.check(mainModule);
        return true;
    } catch (const std::exception& ex) {
        crashMessage = ex.what();
        return false;
    } catch (...) {
        crashMessage = "internal Luau checker fault";
        return false;
    }
}

static bool analysis_safe_check(Luau::Frontend& frontend, const char* mainModule,
                                const Luau::FrontendOptions& optionsOverride, bool accumulateNested,
                                Luau::CheckResult& out, std::string& crashMessage) {
    try {
        Luau::CheckResult checked = frontend.check(mainModule, optionsOverride);
        if (accumulateNested) {
            out = std::move(checked);
            return true;
        }

        if (std::optional<Luau::CheckResult> ownResult =
                frontend.getCheckResult(mainModule, false, optionsOverride.forAutocomplete)) {
            out = std::move(*ownResult);
        } else {
            out = std::move(checked);
        }
        return true;
    } catch (const std::exception& ex) {
        crashMessage = ex.what();
        return false;
    } catch (...) {
        crashMessage = "internal Luau checker fault";
        return false;
    }
}

static bool analysis_safe_check(Luau::Frontend& frontend, const char* mainModule,
                                std::string& crashMessage) {
    try {
        frontend.check(mainModule);
        return true;
    } catch (const std::exception& ex) {
        crashMessage = ex.what();
        return false;
    } catch (...) {
        crashMessage = "internal Luau checker fault";
        return false;
    }
}

static bool analysis_safe_check(Luau::Frontend& frontend, const char* mainModule,
                                const Luau::FrontendOptions& optionsOverride,
                                std::string& crashMessage) {
    try {
        frontend.check(mainModule, optionsOverride);
        return true;
    } catch (const std::exception& ex) {
        crashMessage = ex.what();
        return false;
    } catch (...) {
        crashMessage = "internal Luau checker fault";
        return false;
    }
}

static const char* analysis_primitive_to_string(Luau::PrimitiveType::Type type) {
    switch (type) {
        case Luau::PrimitiveType::NilType:
            return "nil";
        case Luau::PrimitiveType::Boolean:
            return "boolean";
        case Luau::PrimitiveType::Number:
            return "number";
        case Luau::PrimitiveType::String:
            return "string";
        case Luau::PrimitiveType::Thread:
            return "thread";
        case Luau::PrimitiveType::Function:
            return "function";
        case Luau::PrimitiveType::Table:
            return "table";
        case Luau::PrimitiveType::Buffer:
            return "buffer";
        default:
            return "unknown";
    }
}

struct AnalysisTypeSerdeCtx {
    std::unordered_set<Luau::TypeId> seenTypes;
    std::unordered_set<Luau::TypePackId> seenPacks;
    int maxDepth = 6;
};

static void analysis_push_typepack_id(lua_State* L, Luau::TypePackId tp, AnalysisTypeSerdeCtx& ctx,
                                      int depth);

static void analysis_push_type_id(lua_State* L, Luau::TypeId ty, AnalysisTypeSerdeCtx& ctx,
                                  int depth) {
    if (!ty) {
        lua_pushnil(L);
        return;
    }

    // TODO: Something more reasonable than 50!
    if (!lua_checkstack(L, 50))
        luaL_error(L, "luau.parse: stack overflow while serialising type ID");

    Luau::ToStringOptions o = analysis_type_to_string_options();

    lua_createtable(L, 0, 6);
    std::string display = Luau::toString(ty, o);
    lua_pushlstring(L, display.data(), display.size());
    lua_setfield(L, -2, "display");

    if (depth > ctx.maxDepth || ctx.seenTypes.contains(ty)) {
        lua_pushstring(L, "Truncated");
        lua_setfield(L, -2, "kind");
        return;
    }

    ctx.seenTypes.insert(ty);
    Luau::TypeId tf = Luau::follow(ty);

    if (const Luau::FreeType* t = Luau::get<Luau::FreeType>(tf)) {
        lua_pushstring(L, "Free");
        lua_setfield(L, -2, "kind");
        lua_pushinteger(L, t->index);
        lua_setfield(L, -2, "index");
    } else if (const Luau::GenericType* t = Luau::get<Luau::GenericType>(tf)) {
        lua_pushstring(L, "Generic");
        lua_setfield(L, -2, "kind");
        lua_pushlstring(L, t->name.data(), t->name.size());
        lua_setfield(L, -2, "name");
        lua_pushinteger(L, t->index);
        lua_setfield(L, -2, "index");
    } else if (const Luau::PrimitiveType* t = Luau::get<Luau::PrimitiveType>(tf)) {
        lua_pushstring(L, "Primitive");
        lua_setfield(L, -2, "kind");
        lua_pushstring(L, analysis_primitive_to_string(t->type));
        lua_setfield(L, -2, "primitive");
        if (t->metatable) {
            analysis_push_type_id(L, *t->metatable, ctx, depth + 1);
            lua_setfield(L, -2, "metatable");
        }
    } else if (const Luau::SingletonType* t = Luau::get<Luau::SingletonType>(tf)) {
        lua_pushstring(L, "Singleton");
        lua_setfield(L, -2, "kind");
        if (const Luau::BooleanSingleton* b = Luau::get<Luau::BooleanSingleton>(t)) {
            lua_pushstring(L, "boolean");
            lua_setfield(L, -2, "singletonKind");
            lua_pushboolean(L, b->value);
            lua_setfield(L, -2, "value");
        } else if (const Luau::StringSingleton* s = Luau::get<Luau::StringSingleton>(t)) {
            lua_pushstring(L, "string");
            lua_setfield(L, -2, "singletonKind");
            lua_pushlstring(L, s->value.data(), s->value.size());
            lua_setfield(L, -2, "value");
        }
    } else if (const Luau::FunctionType* t = Luau::get<Luau::FunctionType>(tf)) {
        lua_pushstring(L, "Function");
        lua_setfield(L, -2, "kind");
        lua_pushboolean(L, t->hasSelf);
        lua_setfield(L, -2, "hasSelf");
        analysis_push_typepack_id(L, t->argTypes, ctx, depth + 1);
        lua_setfield(L, -2, "args");
        analysis_push_typepack_id(L, t->retTypes, ctx, depth + 1);
        lua_setfield(L, -2, "returns");
    } else if (const Luau::TableType* t = Luau::get<Luau::TableType>(tf)) {
        lua_pushstring(L, "Table");
        lua_setfield(L, -2, "kind");
        lua_createtable(L, 0, (int)t->props.size());
        for (const auto& [name, prop] : t->props) {
            lua_createtable(L, 0, 3);
            if (prop.readTy) {
                analysis_push_type_id(L, *prop.readTy, ctx, depth + 1);
                lua_setfield(L, -2, "read");
            }
            if (prop.writeTy) {
                analysis_push_type_id(L, *prop.writeTy, ctx, depth + 1);
                lua_setfield(L, -2, "write");
            }
            lua_pushboolean(L, prop.deprecated);
            lua_setfield(L, -2, "deprecated");
            lua_setfield(L, -2, name.c_str());
        }
        lua_setfield(L, -2, "props");
        if (t->indexer) {
            lua_createtable(L, 0, 2);
            analysis_push_type_id(L, t->indexer->indexType, ctx, depth + 1);
            lua_setfield(L, -2, "index");
            analysis_push_type_id(L, t->indexer->indexResultType, ctx, depth + 1);
            lua_setfield(L, -2, "result");
            lua_setfield(L, -2, "indexer");
        }
    } else if (const Luau::MetatableType* t = Luau::get<Luau::MetatableType>(tf)) {
        lua_pushstring(L, "Metatable");
        lua_setfield(L, -2, "kind");
        analysis_push_type_id(L, t->table, ctx, depth + 1);
        lua_setfield(L, -2, "table");
        analysis_push_type_id(L, t->metatable, ctx, depth + 1);
        lua_setfield(L, -2, "metatable");
    } else if (const Luau::ExternType* t = Luau::get<Luau::ExternType>(tf)) {
        lua_pushstring(L, "Extern");
        lua_setfield(L, -2, "kind");
        lua_pushlstring(L, t->name.data(), t->name.size());
        lua_setfield(L, -2, "name");
    } else if (Luau::get<Luau::AnyType>(tf)) {
        lua_pushstring(L, "Any");
        lua_setfield(L, -2, "kind");
    } else if (const Luau::UnionType* t = Luau::get<Luau::UnionType>(tf)) {
        lua_pushstring(L, "Union");
        lua_setfield(L, -2, "kind");
        lua_createtable(L, (int)t->options.size(), 0);
        for (size_t i = 0; i < t->options.size(); i++) {
            analysis_push_type_id(L, t->options[i], ctx, depth + 1);
            lua_rawseti(L, -2, (int)(i + 1));
        }
        lua_setfield(L, -2, "parts");
    } else if (const Luau::IntersectionType* t = Luau::get<Luau::IntersectionType>(tf)) {
        lua_pushstring(L, "Intersection");
        lua_setfield(L, -2, "kind");
        lua_createtable(L, (int)t->parts.size(), 0);
        for (size_t i = 0; i < t->parts.size(); i++) {
            analysis_push_type_id(L, t->parts[i], ctx, depth + 1);
            lua_rawseti(L, -2, (int)(i + 1));
        }
        lua_setfield(L, -2, "parts");
    } else if (Luau::get<Luau::UnknownType>(tf)) {
        lua_pushstring(L, "Unknown");
        lua_setfield(L, -2, "kind");
    } else if (Luau::get<Luau::NeverType>(tf)) {
        lua_pushstring(L, "Never");
        lua_setfield(L, -2, "kind");
    } else if (const Luau::NegationType* t = Luau::get<Luau::NegationType>(tf)) {
        lua_pushstring(L, "Negation");
        lua_setfield(L, -2, "kind");
        analysis_push_type_id(L, t->ty, ctx, depth + 1);
        lua_setfield(L, -2, "inner");
    } else if (Luau::get<Luau::NoRefineType>(tf)) {
        lua_pushstring(L, "NoRefine");
        lua_setfield(L, -2, "kind");
    } else if (const Luau::TypeFunctionInstanceType* t =
                   Luau::get<Luau::TypeFunctionInstanceType>(tf)) {
        lua_pushstring(L, "TypeFunctionInstance");
        lua_setfield(L, -2, "kind");
        lua_createtable(L, (int)t->typeArguments.size(), 0);
        for (size_t i = 0; i < t->typeArguments.size(); i++) {
            analysis_push_type_id(L, t->typeArguments[i], ctx, depth + 1);
            lua_rawseti(L, -2, (int)(i + 1));
        }
        lua_setfield(L, -2, "typeArguments");
    } else {
        lua_pushstring(L, "Other");
        lua_setfield(L, -2, "kind");
    }

    ctx.seenTypes.erase(ty);
}

static void analysis_push_typepack_id(lua_State* L, Luau::TypePackId tp, AnalysisTypeSerdeCtx& ctx,
                                      int depth) {
    if (!tp) {
        lua_pushnil(L);
        return;
    }

    lua_createtable(L, 0, 4);

    if (depth > ctx.maxDepth || ctx.seenPacks.contains(tp)) {
        lua_pushstring(L, "Truncated");
        lua_setfield(L, -2, "kind");
        return;
    }
    ctx.seenPacks.insert(tp);

    Luau::TypePackId tpf = Luau::follow(tp);
    if (const Luau::TypePack* p = Luau::get<Luau::TypePack>(tpf)) {
        lua_pushstring(L, "Pack");
        lua_setfield(L, -2, "kind");
        lua_createtable(L, (int)p->head.size(), 0);
        for (size_t i = 0; i < p->head.size(); i++) {
            analysis_push_type_id(L, p->head[i], ctx, depth + 1);
            lua_rawseti(L, -2, (int)(i + 1));
        }
        lua_setfield(L, -2, "head");
        if (p->tail) {
            analysis_push_typepack_id(L, *p->tail, ctx, depth + 1);
            lua_setfield(L, -2, "tail");
        }
    } else if (const Luau::VariadicTypePack* p = Luau::get<Luau::VariadicTypePack>(tpf)) {
        lua_pushstring(L, "Variadic");
        lua_setfield(L, -2, "kind");
        lua_pushboolean(L, p->hidden);
        lua_setfield(L, -2, "hidden");
        analysis_push_type_id(L, p->ty, ctx, depth + 1);
        lua_setfield(L, -2, "type");
    } else if (const Luau::GenericTypePack* p = Luau::get<Luau::GenericTypePack>(tpf)) {
        lua_pushstring(L, "Generic");
        lua_setfield(L, -2, "kind");
        lua_pushlstring(L, p->name.data(), p->name.size());
        lua_setfield(L, -2, "name");
        lua_pushinteger(L, p->index);
        lua_setfield(L, -2, "index");
    } else if (const Luau::FreeTypePack* p = Luau::get<Luau::FreeTypePack>(tpf)) {
        lua_pushstring(L, "Free");
        lua_setfield(L, -2, "kind");
        lua_pushinteger(L, p->index);
        lua_setfield(L, -2, "index");
    } else {
        lua_pushstring(L, "Other");
        lua_setfield(L, -2, "kind");
    }

    ctx.seenPacks.erase(tp);
}

namespace fs = std::filesystem;

static int load_definition(Luau::Frontend& frontend, std::string_view source,
                           const std::string& packageName) {
    auto r1 = frontend.loadDefinitionFile(frontend.globals, frontend.globals.globalScope, source,
                                          packageName, true, false);
    auto r2 = frontend.loadDefinitionFile(frontend.globalsForAutocomplete,
                                          frontend.globalsForAutocomplete.globalScope, source,
                                          packageName, true, true);
    return r1.success && r2.success;
}

struct AnalysisLoadedDefinition {
    std::string name;
    Luau::SourceModule sourceModule;
    Luau::ModulePtr module;
    Luau::SourceModule autocompleteSourceModule;
    Luau::ModulePtr autocompleteModule;
};

static bool load_workspace_definition(Luau::Frontend& frontend, std::string_view source,
                                      const std::string& packageName,
                                      AnalysisLoadedDefinition* state) {
    auto r1 = frontend.loadDefinitionFile(frontend.globals, frontend.globals.globalScope, source,
                                          packageName, false, false);
    auto r2 = frontend.loadDefinitionFile(frontend.globalsForAutocomplete,
                                          frontend.globalsForAutocomplete.globalScope, source,
                                          packageName, false, true);
    if (state) {
        state->name = packageName;
        state->sourceModule = std::move(r1.sourceModule);
        state->module = std::move(r1.module);
        state->autocompleteSourceModule = std::move(r2.sourceModule);
        state->autocompleteModule = std::move(r2.module);
    }
    return r1.success && r2.success;
}

// -- Parse the common "mode" option string ----------------------------------

static Luau::Mode parse_mode_opt(lua_State* L, int idx, Luau::Mode fallback) {
    if (!lua_istable(L, idx)) return fallback;
    lua_getfield(L, idx, "mode");
    if (lua_isstring(L, -1)) {
        const char* s = lua_tostring(L, -1);
        if (strcmp(s, "strict") == 0)
            fallback = Luau::Mode::Strict;
        else if (strcmp(s, "nonstrict") == 0)
            fallback = Luau::Mode::Nonstrict;
        else if (strcmp(s, "nocheck") == 0)
            fallback = Luau::Mode::NoCheck;
    }
    lua_pop(L, 1);
    return fallback;
}

// -- Load definitions from options table ------------------------------------
//
// Reads options.definitions (a sequential table of strings or a table of
// {source=string, name?=string}) and loads each into the AnalysisContext.
// Must be called after AnalysisContext construction, before check().

static void load_definitions_opt(lua_State* L, int optIdx, Luau::Frontend& frontend) {
    if (!lua_istable(L, optIdx)) return;
    lua_getfield(L, optIdx, "definitions");
    if (!lua_istable(L, -1)) {
        lua_pop(L, 1);
        return;
    }
    int defTable = lua_gettop(L);
    int n = (int)lua_objlen(L, defTable);
    for (int i = 1; i <= n; i++) {
        lua_rawgeti(L, defTable, i);
        if (lua_isstring(L, -1)) {
            // Simple string: definition source, auto-name "@def<i>"
            size_t len = 0;
            const char* s = lua_tolstring(L, -1, &len);

            load_definition(frontend, std::string_view(s, len), "@def" + std::to_string(i));
        } else if (lua_istable(L, -1)) {
            // Table with {source, name?}
            lua_getfield(L, -1, "source");
            size_t len = 0;
            const char* s = lua_isstring(L, -1) ? lua_tolstring(L, -1, &len) : nullptr;
            lua_pop(L, 1);

            lua_getfield(L, -1, "name");
            const char* pkg = lua_isstring(L, -1) ? lua_tostring(L, -1) : nullptr;
            lua_pop(L, 1);

            if (s) {
                std::string pkgName = pkg ? std::string(pkg) : ("@def" + std::to_string(i));
                load_definition(frontend, std::string_view(s, len), pkgName);
            }
        }
        lua_pop(L, 1);
    }
    lua_pop(L, 1);  // pop definitions table
}

static void collect_definitions_opt(lua_State* L, int optIdx,
                                    std::vector<std::pair<std::string, std::string>>& out) {
    if (!lua_istable(L, optIdx)) return;
    lua_getfield(L, optIdx, "definitions");
    if (!lua_istable(L, -1)) {
        lua_pop(L, 1);
        return;
    }

    int defTable = lua_gettop(L);
    int n = (int)lua_objlen(L, defTable);
    for (int i = 1; i <= n; i++) {
        lua_rawgeti(L, defTable, i);
        if (lua_isstring(L, -1)) {
            size_t len = 0;
            const char* s = lua_tolstring(L, -1, &len);
            out.emplace_back("@def" + std::to_string(i), std::string(s, len));
        } else if (lua_istable(L, -1)) {
            lua_getfield(L, -1, "source");
            size_t len = 0;
            const char* s = lua_isstring(L, -1) ? lua_tolstring(L, -1, &len) : nullptr;
            std::string source = s ? std::string(s, len) : std::string();
            lua_pop(L, 1);

            lua_getfield(L, -1, "name");
            const char* pkg = lua_isstring(L, -1) ? lua_tostring(L, -1) : nullptr;
            std::string pkgName = pkg ? std::string(pkg) : ("@def" + std::to_string(i));
            lua_pop(L, 1);

            if (s) out.emplace_back(std::move(pkgName), std::move(source));
        }
        lua_pop(L, 1);
    }
    lua_pop(L, 1);
}

// -- Read optional filePath from options table -------------------------------

static void read_file_path_opt(lua_State* L, int optIdx, const char*& filePath,
                               size_t& filePathLen) {
    filePath = nullptr;
    filePathLen = 0;
    if (!lua_istable(L, optIdx)) return;
    lua_getfield(L, optIdx, "filePath");
    if (lua_isstring(L, -1)) filePath = lua_tolstring(L, -1, &filePathLen);
    lua_pop(L, 1);
}

// -- Push a TypeError onto the Lua stack ------------------------------------

static void analysis_push_type_error(lua_State* L, const Luau::Frontend& fe,
                                     const Luau::TypeError& err) {
    lua_createtable(L, 0, 5);

    std::string msg;
    if (const auto* syntax = Luau::get_if<Luau::SyntaxError>(&err.data)) {
        msg = syntax->message;
    } else if (const auto* gbm = Luau::get_if<Luau::GenericBoundsMismatch>(&err.data)) {
        // Luau's stringifier for this error dereferences GenericBoundsMismatch::genericName,
        // a std::string_view that dangles by the time errors are reported (it points at a
        // generic's name captured during subtyping). Reconstruct the message ourselves from
        // the still-valid bound TypeIds and omit the unsafe name to avoid the crash.
        std::string lowerBounds;
        for (size_t i = 0; i < gbm->lowerBounds.size(); ++i) {
            if (i > 0) lowerBounds += " | ";
            lowerBounds += Luau::toString(gbm->lowerBounds[i]);
        }
        std::string upperBounds;
        for (size_t i = 0; i < gbm->upperBounds.size(); ++i) {
            if (i > 0) upperBounds += " & ";
            upperBounds += Luau::toString(gbm->upperBounds[i]);
        }
        msg =
            "No valid instantiation could be inferred for a generic type parameter."
            " It was expected to be at least:\n\t" +
            lowerBounds + "\nand at most:\n\t" + upperBounds +
            "\nbut these types are not compatible with one another.";
    } else {
        msg = Luau::toString(err, Luau::TypeErrorToStringOptions{ fe.fileResolver });
    }

    lua_pushlstring(L, msg.data(), msg.size());
    lua_setfield(L, -2, "message");

    analysis_push_location(L, err.location);
    lua_setfield(L, -2, "location");

    const char* category = "TypeError";
    if (Luau::get_if<Luau::SyntaxError>(&err.data)) category = "SyntaxError";
    lua_pushstring(L, category);
    lua_setfield(L, -2, "category");

    std::string moduleName = fe.fileResolver->getHumanReadableModuleName(err.moduleName);
    if (!moduleName.empty()) {
        lua_pushlstring(L, moduleName.data(), moduleName.size());
        lua_setfield(L, -2, "moduleName");
    }

    lua_pushinteger(L, (lua_Integer)err.code());
    lua_setfield(L, -2, "code");
}

static std::optional<Luau::SolverMode> parse_solver_opt(lua_State* L, int idx) {
    if (!lua_istable(L, idx)) return std::nullopt;
    lua_getfield(L, idx, "solver");
    std::optional<Luau::SolverMode> out = std::nullopt;
    if (lua_isstring(L, -1)) {
        const char* s = lua_tostring(L, -1);
        if (strcmp(s, "new") == 0)
            out = Luau::SolverMode::New;
        else if (strcmp(s, "old") == 0)
            out = Luau::SolverMode::Old;
    }
    lua_pop(L, 1);
    return out;
}

static bool parse_accumulate_nested_opt(lua_State* L, int idx, bool fallback) {
    if (!lua_istable(L, idx)) return fallback;
    lua_getfield(L, idx, "accumulateNested");
    bool out = fallback;
    if (lua_isboolean(L, -1)) out = lua_toboolean(L, -1) != 0;
    lua_pop(L, 1);
    return out;
}

static void analysis_push_lint_warning(lua_State* L, const Luau::LintWarning& warning,
                                       const char* severity) {
    lua_createtable(L, 0, 5);
    lua_pushstring(L, severity);
    lua_setfield(L, -2, "severity");
    lua_pushinteger(L, (lua_Integer)warning.code);
    lua_setfield(L, -2, "code");
    lua_pushstring(L, Luau::LintWarning::getName(warning.code));
    lua_setfield(L, -2, "name");
    lua_pushlstring(L, warning.text.data(), warning.text.size());
    lua_setfield(L, -2, "message");
    analysis_push_location(L, warning.location);
    lua_setfield(L, -2, "location");
}

struct EryxFileResolver : Luau::FileResolver {
    std::string mainSource;
    Luau::ModuleName mainModule;  // absolute path or "=main" fallback
    std::unordered_map<Luau::ModuleName, std::string> managedSources;
    mutable lua_State* helperState = nullptr;

    ~EryxFileResolver() {
        if (helperState) {
            eryx_destroy_environment(helperState);
        }
    }

    lua_State* getHelperState() const {
        if (!helperState) helperState = eryx_initialise_environment(nullptr);
        return helperState;
    }

    static RequireContext requireContextForModuleName(const Luau::ModuleName& name) {
        RequireContext ctx;
        ctx.root = fs::current_path();

        if (name == "=main") {
            ctx.selfDir = ctx.root;
            ctx.callerDir = ctx.root;
            return ctx;
        }

        if (name.starts_with(CHUNK_PREFIX_ERYX)) {
            ctx.isEmbedded = true;
            std::string key = name.substr(CHUNK_PREFIX_ERYX_LEN);
            size_t lastSlash = key.rfind('/');
            ctx.embeddedSelfDir = (lastSlash != std::string::npos) ? key.substr(0, lastSlash) : "";

            std::string stem = (lastSlash != std::string::npos) ? key.substr(lastSlash + 1) : key;
            if (stem == "init") {
                ctx.isInit = true;
                size_t parentSlash = ctx.embeddedSelfDir.rfind('/');
                ctx.embeddedCallerDir = (parentSlash != std::string::npos)
                                            ? ctx.embeddedSelfDir.substr(0, parentSlash)
                                            : "";
            } else {
                ctx.embeddedCallerDir = ctx.embeddedSelfDir;
            }

            return ctx;
        }

        if (name.starts_with(CHUNK_PREFIX_VFS)) {
            ctx.isVFS = true;
            std::string key = name.substr(CHUNK_PREFIX_VFS_LEN);

            if (key.size() > 5 && key.substr(key.size() - 5) == ".luau")
                key.resize(key.size() - 5);
            else if (key.size() > 4 && key.substr(key.size() - 4) == ".lua")
                key.resize(key.size() - 4);

            size_t lastSlash = key.rfind('/');
            ctx.vfsSelfDir = (lastSlash != std::string::npos) ? key.substr(0, lastSlash) : "";

            std::string stem = (lastSlash != std::string::npos) ? key.substr(lastSlash + 1) : key;
            if (stem == "init") {
                ctx.isInit = true;
                size_t parentSlash = ctx.vfsSelfDir.rfind('/');
                ctx.vfsCallerDir =
                    (parentSlash != std::string::npos) ? ctx.vfsSelfDir.substr(0, parentSlash) : "";
            } else {
                ctx.vfsCallerDir = ctx.vfsSelfDir;
            }

            return ctx;
        }

        fs::path modulePath(name);
        ctx.selfDir = modulePath.parent_path();
        if (ctx.selfDir.empty()) ctx.selfDir = ctx.root;

        if (modulePath.stem().string() == "init") {
            ctx.isInit = true;
            ctx.callerDir = ctx.selfDir.parent_path();
        } else {
            ctx.callerDir = ctx.selfDir;
        }

        if (ctx.callerDir.empty()) ctx.callerDir = ctx.root;
        return ctx;
    }

    std::optional<Luau::SourceCode> readSource(const Luau::ModuleName& name) override {
        auto managed = managedSources.find(name);
        if (managed != managedSources.end()) {
            return Luau::SourceCode{ managed->second, Luau::SourceCode::Module };
        }

        if (name == mainModule) {
            return Luau::SourceCode{ mainSource, Luau::SourceCode::Module };
        }

        // VFS modules (prefixed with @@vfs/)
        if (name.starts_with(CHUNK_PREFIX_VFS)) {
            std::string vfsPath = name.substr(CHUNK_PREFIX_VFS_LEN);
            auto data = vfs_read_file(vfsPath);
            if (data.empty()) return std::nullopt;
            std::string src(reinterpret_cast<const char*>(data.data()), data.size());
            return Luau::SourceCode{ std::move(src), Luau::SourceCode::Module };
        }

        // Embedded script modules (prefixed with @@eryx/)
        if (name.starts_with(CHUNK_PREFIX_ERYX)) {
            std::string key = name.substr(CHUNK_PREFIX_ERYX_LEN);
            auto* scripts = eryx_get_embedded_script_modules();
            if (scripts) {
                for (const EmbeddedScriptModule* m = scripts; m->modulePath; ++m) {
                    if (key == m->modulePath) {
                        return Luau::SourceCode{ std::string(m->source), Luau::SourceCode::Module };
                    }
                }
            }
            return std::nullopt;
        }

        // Filesystem modules
        try {
            if (!fs::exists(name)) return std::nullopt;
            std::ifstream f(name, std::ios::binary);
            if (!f) return std::nullopt;
            std::string src((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
            return Luau::SourceCode{ std::move(src), Luau::SourceCode::Module };
        } catch (...) {
            return std::nullopt;
        }
    }

    std::optional<Luau::ModuleInfo> resolveModule(const Luau::ModuleInfo* context,
                                                  Luau::AstExpr* node,
                                                  const Luau::TypeCheckLimits&) override {
        auto expr = node->as<Luau::AstExprConstantString>();
        if (!expr) return std::nullopt;
        std::string requirePath(expr->value.data, expr->value.size);

        lua_State* CL = getHelperState();
        RequireContext requireContext = context ? requireContextForModuleName(context->name)
                                                : requireContextForModuleName(mainModule);

        // eryx_resolve_module may call luaL_error for invalid aliases. Wrap in
        // lua_cpcall so a Lua error is caught rather than hitting abort() from
        // luaD_throw finding no protected-call frame.
        struct ResolveArgs {
            RequireContext* ctx;
            const std::string* path;
            std::optional<LocatedModule> result;
        } args{ &requireContext, &requirePath, std::nullopt };

        int status = lua_cpcall(
            CL,
            [](lua_State* L) -> int {
                auto* a = static_cast<ResolveArgs*>(lua_touserdata(L, 1));
                a->result = eryx_resolve_module(L, *a->ctx, *a->path);
                return 0;
            },
            &args);

        if (status != 0) {
            lua_pop(CL, 1);  // discard error message
            return std::nullopt;
        }

        auto resolved = args.result;
        if (!resolved) return std::nullopt;

        switch (resolved->type) {
            case LocatedModule::TYPE_FILE:
                return Luau::ModuleInfo{ resolved->path };
            case LocatedModule::TYPE_VFS:
                return Luau::ModuleInfo{ std::string(CHUNK_PREFIX_VFS) + resolved->path };
            case LocatedModule::TYPE_EMBEDDED_SCRIPT:
                return Luau::ModuleInfo{ std::string(CHUNK_PREFIX_ERYX) + resolved->path };
            case LocatedModule::TYPE_EMBEDDED_NATIVE:
                return std::nullopt;  // native modules have no analyzable source
        }
        return std::nullopt;
    }
};

struct EryxConfigResolver : Luau::ConfigResolver {
    Luau::Mode defaultMode;
    lua_State* L;
    mutable std::map<std::string, Luau::Config> cache;
    mutable lua_State* helperState = nullptr;

    ~EryxConfigResolver() {
        if (helperState) {
            eryx_destroy_environment(helperState);
        }
    }

    lua_State* getHelperState() const {
        if (!helperState) helperState = eryx_initialise_environment(nullptr);
        return helperState;
    }

    const Luau::Config& getConfig(const Luau::ModuleName& name,
                                  const Luau::TypeCheckLimits& limits) const override {
        if (name[0] == '=') {
            Luau::Config cfg;
            cfg.mode = defaultMode;
            auto [inserted, ok] = cache.emplace(name, std::move(cfg));
            return inserted->second;
        }

        fs::path dir;
        std::string vfsDir;
        try {
            // VFS modules have names like @@vfs/subdir/file.luau -
            // strip the prefix and use the VFS directory directly.
            if (name.starts_with(CHUNK_PREFIX_VFS)) {
                std::string vfsPath = name.substr(CHUNK_PREFIX_VFS_LEN);
                fs::path vfsParent = fs::path(vfsPath).parent_path();
                vfsDir = vfsParent.generic_string();
            } else {
                dir = fs::path(name).parent_path();
            }
        } catch (...) {
            Luau::Config cfg;
            cfg.mode = defaultMode;
            auto [inserted, ok] = cache.emplace(name, std::move(cfg));
            return inserted->second;
        }

        std::string key = vfsDir.empty() ? dir.string() : ("@@vfs/" + vfsDir);
        if (cache.contains(key)) return cache.at(key);

        lua_State* CL = getHelperState();

        std::unique_ptr<LocatedConfig> info(eryx_locate_config(CL, dir, std::nullopt, vfsDir));

        if (info->found) {
            Luau::Config cfg;
            cfg.mode = info->languageMode;
            cfg.enabledLint.warningMask = info->enabledLints;
            cfg.fatalLint.warningMask = info->fatalLints;
            cfg.lintErrors = info->lintErrors;
            cfg.typeErrors = info->typeErrors;
            cfg.globals = info->globals;

            for (const auto& [aliasKey, aliasValue] : info->aliases) {
                cfg.setAlias(aliasKey, aliasValue.path, aliasValue.configPath);
            }

            auto [inserted, ok] = cache.emplace(key, std::move(cfg));
            return inserted->second;
        }

        Luau::Config cfg;
        cfg.mode = defaultMode;
        auto [inserted, ok] = cache.emplace(key, std::move(cfg));
        return inserted->second;
    }

    void clearCache() const { cache.clear(); }
};

static std::string analysis_path_to_string(const fs::path& p) {
    if (p.empty()) return std::string();
    auto u8 = p.generic_u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

static std::string analysis_canonical_file_path(std::string_view path) {
    fs::path input{ std::string(path) };
    std::error_code ec;
    fs::path resolved = fs::weakly_canonical(input, ec);
    if (ec) {
        ec.clear();
        resolved = fs::absolute(input, ec);
        if (ec) resolved = input;
    }
    return analysis_path_to_string(resolved);
}

static void analysis_push_check_result(lua_State* L, Luau::Frontend& frontend,
                                       const char* mainModule, const Luau::CheckResult& cr,
                                       bool checkOk, const std::string& crashMessage,
                                       bool annotate) {
    lua_createtable(L, 0, 3);

    lua_createtable(L, checkOk ? (int)cr.errors.size() : 1, 0);
    if (!checkOk) {
        std::string msg = "luau.check failed: " + crashMessage;
        analysis_push_internal_error(L, msg.c_str());
        lua_rawseti(L, -2, 1);
    } else {
        for (size_t i = 0; i < cr.errors.size(); i++) {
            analysis_push_type_error(L, frontend, cr.errors[i]);
            lua_rawseti(L, -2, (int)(i + 1));
        }
    }
    lua_setfield(L, -2, "errors");

    lua_createtable(L, 0, 3);
    lua_createtable(L, checkOk ? (int)cr.lintResult.errors.size() : 0, 0);
    if (checkOk) {
        for (size_t i = 0; i < cr.lintResult.errors.size(); i++) {
            analysis_push_lint_warning(L, cr.lintResult.errors[i], "error");
            lua_rawseti(L, -2, (int)(i + 1));
        }
    }
    lua_setfield(L, -2, "errors");

    lua_createtable(L, checkOk ? (int)cr.lintResult.warnings.size() : 0, 0);
    if (checkOk) {
        for (size_t i = 0; i < cr.lintResult.warnings.size(); i++) {
            analysis_push_lint_warning(L, cr.lintResult.warnings[i], "warning");
            lua_rawseti(L, -2, (int)(i + 1));
        }
    }
    lua_setfield(L, -2, "warnings");

    lua_createtable(
        L, checkOk ? (int)(cr.lintResult.errors.size() + cr.lintResult.warnings.size()) : 0, 0);
    int allIndex = 1;
    if (checkOk) {
        for (size_t i = 0; i < cr.lintResult.errors.size(); i++) {
            analysis_push_lint_warning(L, cr.lintResult.errors[i], "error");
            lua_rawseti(L, -2, allIndex++);
        }
        for (size_t i = 0; i < cr.lintResult.warnings.size(); i++) {
            analysis_push_lint_warning(L, cr.lintResult.warnings[i], "warning");
            lua_rawseti(L, -2, allIndex++);
        }
    }
    lua_setfield(L, -2, "all");
    lua_setfield(L, -2, "lints");

    if (annotate && checkOk) {
        Luau::SourceModule* sm = frontend.getSourceModule(mainModule);
        Luau::ModulePtr m = frontend.moduleResolver.getModule(mainModule);
        if (sm && m) {
            Luau::attachTypeData(*sm, *m);
            std::string annotated = Luau::prettyPrintWithTypes(*sm->root);
            lua_pushlstring(L, annotated.data(), annotated.size());
        } else {
            lua_pushnil(L);
        }
        lua_setfield(L, -2, "annotated");
    }
}

static void analysis_push_autocomplete_result(lua_State* L,
                                              const Luau::AutocompleteResult& acResult,
                                              bool detailed) {
    lua_createtable(L, 0, 2);

    const char* ctxStr = "Unknown";
    switch (acResult.context) {
        case Luau::AutocompleteContext::Expression:
            ctxStr = "Expression";
            break;
        case Luau::AutocompleteContext::Statement:
            ctxStr = "Statement";
            break;
        case Luau::AutocompleteContext::Property:
            ctxStr = "Property";
            break;
        case Luau::AutocompleteContext::Type:
            ctxStr = "Type";
            break;
        case Luau::AutocompleteContext::Keyword:
            ctxStr = "Keyword";
            break;
        case Luau::AutocompleteContext::String:
            ctxStr = "String";
            break;
        default:
            break;
    }
    lua_pushstring(L, ctxStr);
    lua_setfield(L, -2, "context");

    lua_createtable(L, 0, (int)acResult.entryMap.size());
    for (const auto& [name, entry] : acResult.entryMap) {
        lua_createtable(L, 0, 4);

        const char* kindStr = "Unknown";
        switch ((int)entry.kind) {
            case (int)Luau::AutocompleteEntryKind::Property:
                kindStr = "Property";
                break;
            case (int)Luau::AutocompleteEntryKind::Binding:
                kindStr = "Binding";
                break;
            case (int)Luau::AutocompleteEntryKind::Keyword:
                kindStr = "Keyword";
                break;
            case (int)Luau::AutocompleteEntryKind::String:
                kindStr = "String";
                break;
            case (int)Luau::AutocompleteEntryKind::Type:
                kindStr = "Type";
                break;
            case (int)Luau::AutocompleteEntryKind::Module:
                kindStr = "Module";
                break;
            case (int)Luau::AutocompleteEntryKind::GeneratedFunction:
                kindStr = "GeneratedFunction";
                break;
            case (int)Luau::AutocompleteEntryKind::RequirePath:
                kindStr = "RequirePath";
                break;
            default:
                break;
        }
        lua_pushstring(L, kindStr);
        lua_setfield(L, -2, "kind");

        if (entry.type) {
            Luau::ToStringOptions o = analysis_type_to_string_options();
            std::string s = Luau::toString(*entry.type, o);
            lua_pushlstring(L, s.data(), s.size());
            lua_setfield(L, -2, "type");
            if (detailed) {
                AnalysisTypeSerdeCtx ctx;
                analysis_push_type_id(L, *entry.type, ctx, 0);
                lua_setfield(L, -2, "typeDetail");
            }
        }

        if (entry.deprecated) {
            lua_pushboolean(L, true);
            lua_setfield(L, -2, "deprecated");
        }

        if (entry.documentationSymbol) {
            lua_pushlstring(L, entry.documentationSymbol->data(),
                            entry.documentationSymbol->size());
            lua_setfield(L, -2, "documentationSymbol");
        }

        if (entry.typeCorrect != Luau::TypeCorrectKind::None) {
            const char* tc = entry.typeCorrect == Luau::TypeCorrectKind::Correct
                                 ? "Correct"
                                 : "CorrectFunctionResult";
            lua_pushstring(L, tc);
            lua_setfield(L, -2, "typeCorrect");
        }

        if (entry.insertText) {
            lua_pushlstring(L, entry.insertText->data(), entry.insertText->size());
            lua_setfield(L, -2, "insertText");
        }

        if (entry.parens != Luau::ParenthesesRecommendation::None) {
            const char* p = entry.parens == Luau::ParenthesesRecommendation::CursorAfter
                                ? "CursorAfter"
                                : "CursorInside";
            lua_pushstring(L, p);
            lua_setfield(L, -2, "parens");
        }

        lua_setfield(L, -2, name.c_str());
    }
    lua_setfield(L, -2, "entries");
}

static bool analysis_push_type_at_from_checked_module(lua_State* L, Luau::Module& m,
                                                      Luau::SourceModule& sm, Luau::Position pos,
                                                      bool detailed) {
    if (auto ty = Luau::findTypeAtPosition(m, sm, pos)) {
        Luau::ToStringOptions o = analysis_type_to_string_options();
        std::string s = Luau::toString(*ty, o);
        if (detailed) {
            lua_createtable(L, 0, 3);
            lua_pushlstring(L, s.data(), s.size());
            lua_setfield(L, -2, "display");
            lua_pushstring(L, "Expression");
            lua_setfield(L, -2, "source");
            AnalysisTypeSerdeCtx ctx;
            analysis_push_type_id(L, *ty, ctx, 0);
            lua_setfield(L, -2, "type");
        } else {
            lua_pushlstring(L, s.data(), s.size());
        }
        return true;
    }

    if (auto binding = Luau::findBindingAtPosition(m, sm, pos)) {
        Luau::ToStringOptions o = analysis_type_to_string_options();
        std::string s = Luau::toString(binding->typeId, o);
        if (detailed) {
            lua_createtable(L, 0, 3);
            lua_pushlstring(L, s.data(), s.size());
            lua_setfield(L, -2, "display");
            lua_pushstring(L, "Binding");
            lua_setfield(L, -2, "source");
            AnalysisTypeSerdeCtx ctx;
            analysis_push_type_id(L, binding->typeId, ctx, 0);
            lua_setfield(L, -2, "type");
        } else {
            lua_pushlstring(L, s.data(), s.size());
        }
        return true;
    }

    for (const auto& [scopeLoc, scope] : m.scopes) {
        for (auto it = scope->bindings.begin(); it != scope->bindings.end(); ++it) {
            if (it->second.location.containsClosed(pos)) {
                Luau::ToStringOptions o = analysis_type_to_string_options();
                std::string s = Luau::toString(it->second.typeId, o);
                if (detailed) {
                    lua_createtable(L, 0, 3);
                    lua_pushlstring(L, s.data(), s.size());
                    lua_setfield(L, -2, "display");
                    lua_pushstring(L, "ScopeBinding");
                    lua_setfield(L, -2, "source");
                    AnalysisTypeSerdeCtx ctx;
                    analysis_push_type_id(L, it->second.typeId, ctx, 0);
                    lua_setfield(L, -2, "type");
                } else {
                    lua_pushlstring(L, s.data(), s.size());
                }
                return true;
            }
        }
    }

    return false;
}

static bool analysis_push_typeof_module_result(lua_State* L, Luau::Frontend& frontend,
                                               const Luau::ModulePtr& m, bool detailed) {
    if (!m || !m->returnType) {
        return false;
    }

    Luau::ToStringOptions o = analysis_type_to_string_options();
    std::string s = Luau::toString(m->returnType, o);
    if (detailed) {
        lua_createtable(L, 0, 4);
        lua_pushlstring(L, s.data(), s.size());
        lua_setfield(L, -2, "display");
        lua_pushstring(L, "Module");
        lua_setfield(L, -2, "source");
        AnalysisTypeSerdeCtx ctx;
        analysis_push_typepack_id(L, m->returnType, ctx, 0);
        lua_setfield(L, -2, "typePack");
        std::string readable = frontend.fileResolver->getHumanReadableModuleName(m->name);
        if (!readable.empty()) {
            lua_pushlstring(L, readable.data(), readable.size());
            lua_setfield(L, -2, "moduleName");
        }
    } else {
        lua_pushlstring(L, s.data(), s.size());
    }
    return true;
}

struct AnalysisWorkspace {
    EryxFileResolver fileResolver;
    EryxConfigResolver configResolver;
    std::unique_ptr<Luau::Frontend> frontend;
    Luau::FrontendOptions checkOptions;
    Luau::Mode mode = Luau::Mode::Strict;
    std::optional<Luau::SolverMode> solverMode = Luau::SolverMode::New;
    std::unordered_set<std::string> seenModules;
    std::vector<std::pair<std::string, std::string>> definitions;
    std::vector<AnalysisLoadedDefinition> loadedDefinitions;
};

static udataRef* analysis_workspace_ref(lua_State* L);

static AnalysisWorkspace* analysis_check_workspace(lua_State* L, int idx) {
    return static_cast<AnalysisWorkspace*>(eryxUdata_checkudata(L, analysis_workspace_ref(L), idx));
}

static void analysis_workspace_mark_dirty_if_graph_missing(AnalysisWorkspace* ws,
                                                           const std::string& moduleName) {
    Luau::ModulePtr module = ws->frontend->moduleResolver.getModule(moduleName);
    if (module && module->internalTypes.types.empty()) {
        ws->frontend->markDirty(moduleName);
    }
}

static std::string analysis_workspace_module_name_arg(lua_State* L, int idx) {
    return analysis_canonical_file_path(luaL_checkstring(L, idx));
}

static Luau::Position analysis_position_arg(lua_State* L, int lineIdx, int colIdx) {
    int line = (int)luaL_checkinteger(L, lineIdx);
    int col = (int)luaL_checkinteger(L, colIdx);
    return Luau::Position{ (unsigned)std::max(line - 1, 0), (unsigned)std::max(col - 1, 0) };
}

static bool analysis_bool_field(lua_State* L, int idx, const char* name, bool fallback) {
    if (!lua_istable(L, idx)) return fallback;
    lua_getfield(L, idx, name);
    bool out = fallback;
    if (lua_isboolean(L, -1)) out = lua_toboolean(L, -1) != 0;
    lua_pop(L, 1);
    return out;
}

static bool analysis_workspace_check_for_query(lua_State* L, AnalysisWorkspace* ws,
                                               const Luau::ModuleName& moduleName,
                                               bool forAutocomplete, bool retainFullTypeGraphs,
                                               Luau::SourceModule*& sourceModule,
                                               Luau::ModulePtr& module) {
    AnalysisCancellationScope cancellation;
    Luau::FrontendOptions opts = ws->checkOptions;
    opts.forAutocomplete = forAutocomplete;
    opts.retainFullTypeGraphs = retainFullTypeGraphs;
    cancellation.apply(opts);
    if (retainFullTypeGraphs) analysis_workspace_mark_dirty_if_graph_missing(ws, moduleName);

    std::string crashMessage;
    if (!analysis_safe_check(*ws->frontend, moduleName.c_str(), opts, crashMessage)) {
        analysis_throw_if_cancelled(L, cancellation);
        return false;
    }

    analysis_throw_if_cancelled(L, cancellation);
    ws->seenModules.insert(moduleName);
    sourceModule = ws->frontend->getSourceModule(moduleName);
    module = forAutocomplete ? ws->frontend->moduleResolverForAutocomplete.getModule(moduleName)
                             : ws->frontend->moduleResolver.getModule(moduleName);
    if (!module) module = ws->frontend->moduleResolver.getModule(moduleName);
    return sourceModule && module;
}

static void analysis_push_optional_location(lua_State* L,
                                            const std::optional<Luau::Location>& loc) {
    if (loc)
        analysis_push_location(L, *loc);
    else
        lua_pushnil(L);
}

static void analysis_push_module_location(lua_State* L, Luau::Frontend& frontend,
                                          const Luau::ModuleName& moduleName,
                                          const Luau::Location& loc) {
    lua_createtable(L, 0, 4);
    lua_pushlstring(L, moduleName.data(), moduleName.size());
    lua_setfield(L, -2, "moduleName");
    std::string readable = frontend.fileResolver->getHumanReadableModuleName(moduleName);
    if (!readable.empty()) {
        lua_pushlstring(L, readable.data(), readable.size());
        lua_setfield(L, -2, "humanReadableName");
    }
    analysis_push_location(L, loc);
    lua_setfield(L, -2, "location");
}

static std::optional<Luau::Location> analysis_type_definition_location(Luau::TypeId ty) {
    ty = Luau::follow(ty);
    if (auto ftv = Luau::get<Luau::FunctionType>(ty)) {
        if (ftv->definition) return ftv->definition->originalNameLocation;
    } else if (auto ttv = Luau::get<Luau::TableType>(ty)) {
        return ttv->definitionLocation;
    } else if (auto mtv = Luau::get<Luau::MetatableType>(ty)) {
        return analysis_type_definition_location(mtv->table);
    } else if (auto etv = Luau::get<Luau::ExternType>(ty)) {
        return etv->definitionLocation;
    }
    return std::nullopt;
}

static std::optional<Luau::ModuleName> analysis_type_definition_module(Luau::TypeId ty) {
    ty = Luau::follow(ty);
    return Luau::getDefinitionModuleName(ty);
}

struct AnalysisFindNodeType : public Luau::AstVisitor {
    Luau::Position pos;
    Luau::Position documentEnd;
    Luau::AstNode* best = nullptr;
    bool closed = false;

    AnalysisFindNodeType(Luau::Position pos, Luau::Position documentEnd, bool closed)
        : pos(pos), documentEnd(documentEnd), closed(closed) {}

    bool isCloserMatch(Luau::Location& loc) const {
        return (closed ? loc.containsClosed(pos) : loc.contains(pos)) &&
               (!best || best->location.encloses(loc));
    }

    bool visit(Luau::AstNode* node) override {
        if (isCloserMatch(node->location)) {
            best = node;
            return true;
        }
        if (node->location.end == documentEnd && pos >= documentEnd) {
            best = node;
            return true;
        }
        return false;
    }

    bool visit(Luau::AstType* node) override { return visit(static_cast<Luau::AstNode*>(node)); }
    bool visit(Luau::AstTypePack* node) override {
        return visit(static_cast<Luau::AstNode*>(node));
    }
    bool visit(Luau::AstGenericType*) override { return false; }
    bool visit(Luau::AstGenericTypePack*) override { return false; }

    bool visit(Luau::AstStatBlock* block) override {
        visit(static_cast<Luau::AstNode*>(block));
        for (Luau::AstStat* stat : block->body) {
            if (stat->location.end < pos) continue;
            if (stat->location.begin > pos) break;
            stat->visit(this);
        }
        return false;
    }
};

static Luau::AstNode* analysis_find_node_or_type_at_position(const Luau::SourceModule& source,
                                                             Luau::Position pos,
                                                             bool closed = false) {
    const Luau::Position end = source.root->location.end;
    if (pos < source.root->location.begin) return source.root;
    if (pos > end) pos = end;
    AnalysisFindNodeType finder{ pos, end, closed };
    finder.visit(source.root);
    return finder.best;
}

struct AnalysisFindSymbolReferences : public Luau::AstVisitor {
    Luau::Symbol symbol;
    std::vector<Luau::Location> result;

    explicit AnalysisFindSymbolReferences(Luau::Symbol symbol) : symbol(symbol) {}

    bool visitLocal(Luau::AstLocal* local) const { return Luau::Symbol(local) == symbol; }
    bool visitGlobal(const Luau::AstName& name) const { return Luau::Symbol(name) == symbol; }

    bool visit(Luau::AstStatLocalFunction* fn) override {
        if (visitLocal(fn->name)) result.push_back(fn->name->location);
        return true;
    }
    bool visit(Luau::AstStatLocal* stat) override {
        for (Luau::AstLocal* local : stat->vars) {
            if (visitLocal(local)) result.push_back(local->location);
        }
        return true;
    }
    bool visit(Luau::AstExprLocal* local) override {
        if (visitLocal(local->local)) result.push_back(local->location);
        return true;
    }
    bool visit(Luau::AstExprGlobal* global) override {
        if (visitGlobal(global->name)) result.push_back(global->location);
        return true;
    }
    bool visit(Luau::AstExprFunction* fn) override {
        for (Luau::AstLocal* local : fn->args) {
            if (visitLocal(local)) result.push_back(local->location);
        }
        return true;
    }
    bool visit(Luau::AstStatFor* stat) override {
        if (visitLocal(stat->var)) result.push_back(stat->var->location);
        return true;
    }
    bool visit(Luau::AstStatForIn* stat) override {
        for (Luau::AstLocal* local : stat->vars) {
            if (visitLocal(local)) result.push_back(local->location);
        }
        return true;
    }
    bool visit(Luau::AstType*) override { return true; }
    bool visit(Luau::AstTypePack*) override { return true; }
    bool visit(Luau::AstTypeReference* ref) override {
        if (ref->prefix && symbol.local && ref->prefix.value() == symbol.astName())
            result.push_back(ref->prefixLocation.value());
        return true;
    }
};

struct AnalysisFindTypeReferences : public Luau::AstVisitor {
    Luau::Name typeName;
    std::optional<Luau::Name> prefix;
    std::vector<Luau::Location> result;

    AnalysisFindTypeReferences(Luau::Name typeName, std::optional<Luau::Name> prefix)
        : typeName(std::move(typeName)), prefix(std::move(prefix)) {}

    bool visit(Luau::AstType*) override { return true; }
    bool visit(Luau::AstTypePack*) override { return true; }
    bool visit(Luau::AstTypeReference* ref) override {
        bool prefixMatches =
            (!prefix && !ref->prefix) || (prefix && ref->prefix && ref->prefix->value == *prefix);
        if (ref->name.value == typeName && prefixMatches) result.push_back(ref->nameLocation);
        return true;
    }
};

static void analysis_push_location_array(lua_State* L, Luau::Frontend& frontend,
                                         const Luau::ModuleName& moduleName,
                                         const std::vector<Luau::Location>& locations) {
    lua_createtable(L, (int)locations.size(), 0);
    for (size_t i = 0; i < locations.size(); ++i) {
        analysis_push_module_location(L, frontend, moduleName, locations[i]);
        lua_rawseti(L, -2, (int)(i + 1));
    }
}

static void analysis_workspace_rebuild_frontend(AnalysisWorkspace* ws) {
    if (ws->solverMode) {
        ws->frontend = std::make_unique<Luau::Frontend>(*ws->solverMode,
                                                        (Luau::FileResolver*)&ws->fileResolver,
                                                        &ws->configResolver, ws->checkOptions);
    } else {
        ws->frontend = std::make_unique<Luau::Frontend>((Luau::FileResolver*)&ws->fileResolver,
                                                        &ws->configResolver, ws->checkOptions);
    }

    Luau::registerBuiltinGlobals(*ws->frontend, ws->frontend->globals);
    Luau::freeze(ws->frontend->globals.globalTypes);
    ws->loadedDefinitions.clear();
    for (const auto& [name, source] : ws->definitions) {
        AnalysisLoadedDefinition state;
        load_workspace_definition(*ws->frontend, source, name, &state);
        ws->loadedDefinitions.push_back(std::move(state));
    }
    ws->seenModules.clear();
}

static void analysis_workspace_push_dirty_modules(
    lua_State* L, const std::vector<Luau::ModuleName>& dirtyModules) {
    lua_createtable(L, (int)dirtyModules.size(), 0);
    for (size_t i = 0; i < dirtyModules.size(); i++) {
        lua_pushlstring(L, dirtyModules[i].data(), dirtyModules[i].size());
        lua_rawseti(L, -2, (int)(i + 1));
    }
}

template <typename Container>
static void analysis_workspace_push_module_name_list(lua_State* L, const Container& modules) {
    lua_createtable(L, (int)modules.size(), 0);
    int i = 1;
    for (const Luau::ModuleName& moduleName : modules) {
        lua_pushlstring(L, moduleName.data(), moduleName.size());
        lua_rawseti(L, -2, i++);
    }
}

static void analysis_workspace_push_stats(lua_State* L, const Luau::Frontend::Stats& stats) {
    lua_createtable(L, 0, 12);
    lua_pushinteger(L, (lua_Integer)stats.files);
    lua_setfield(L, -2, "files");
    lua_pushinteger(L, (lua_Integer)stats.lines);
    lua_setfield(L, -2, "lines");
    lua_pushinteger(L, (lua_Integer)stats.filesStrict);
    lua_setfield(L, -2, "filesStrict");
    lua_pushinteger(L, (lua_Integer)stats.filesNonstrict);
    lua_setfield(L, -2, "filesNonstrict");
    lua_pushinteger(L, (lua_Integer)stats.typesAllocated);
    lua_setfield(L, -2, "typesAllocated");
    lua_pushinteger(L, (lua_Integer)stats.typePacksAllocated);
    lua_setfield(L, -2, "typePacksAllocated");
    lua_pushinteger(L, (lua_Integer)stats.boolSingletonsMinted);
    lua_setfield(L, -2, "boolSingletonsMinted");
    lua_pushinteger(L, (lua_Integer)stats.strSingletonsMinted);
    lua_setfield(L, -2, "strSingletonsMinted");
    lua_pushinteger(L, (lua_Integer)stats.uniqueStrSingletonsMinted);
    lua_setfield(L, -2, "uniqueStrSingletonsMinted");
    lua_pushnumber(L, stats.timeRead);
    lua_setfield(L, -2, "timeRead");
    lua_pushnumber(L, stats.timeParse);
    lua_setfield(L, -2, "timeParse");
    lua_pushnumber(L, stats.timeCheck);
    lua_setfield(L, -2, "timeCheck");
    lua_pushnumber(L, stats.timeLint);
    lua_setfield(L, -2, "timeLint");
    lua_pushinteger(L, (lua_Integer)stats.dynamicConstraintsCreated);
    lua_setfield(L, -2, "dynamicConstraintsCreated");
}

static void analysis_workspace_push_module_info(lua_State* L, AnalysisWorkspace* ws,
                                                const Luau::ModuleName& moduleName) {
    lua_createtable(L, 0, 11);

    lua_pushlstring(L, moduleName.data(), moduleName.size());
    lua_setfield(L, -2, "moduleName");

    std::string readable = ws->frontend->fileResolver->getHumanReadableModuleName(moduleName);
    if (!readable.empty()) {
        lua_pushlstring(L, readable.data(), readable.size());
        lua_setfield(L, -2, "humanReadableName");
    }

    lua_pushboolean(L, ws->fileResolver.managedSources.count(moduleName) != 0);
    lua_setfield(L, -2, "managed");

    bool hasSourceModule = ws->frontend->getSourceModule(moduleName) != nullptr;
    lua_pushboolean(L, hasSourceModule);
    lua_setfield(L, -2, "parsed");

    lua_pushboolean(L, ws->frontend->isDirty(moduleName, false));
    lua_setfield(L, -2, "dirty");
    lua_pushboolean(L, ws->frontend->isDirty(moduleName, true));
    lua_setfield(L, -2, "autocompleteDirty");
    lua_pushboolean(L, ws->frontend->allModuleDependenciesValid(moduleName, false));
    lua_setfield(L, -2, "dependenciesValid");
    lua_pushboolean(L, ws->frontend->allModuleDependenciesValid(moduleName, true));
    lua_setfield(L, -2, "autocompleteDependenciesValid");

    auto it = ws->frontend->sourceNodes.find(moduleName);
    if (it != ws->frontend->sourceNodes.end() && it->second) {
        analysis_workspace_push_module_name_list(L, it->second->requireSet);
        lua_setfield(L, -2, "dependencies");
        analysis_workspace_push_module_name_list(L, it->second->dependents);
        lua_setfield(L, -2, "dependents");
    } else {
        lua_createtable(L, 0, 0);
        lua_setfield(L, -2, "dependencies");
        lua_createtable(L, 0, 0);
        lua_setfield(L, -2, "dependents");
    }
}

static void analysis_workspace_push_parse_result(lua_State* L, AnalysisWorkspace* ws,
                                                 const Luau::ModuleName& moduleName) {
    lua_createtable(L, 0, 4);
    lua_pushboolean(L, true);
    lua_setfield(L, -2, "ok");
    analysis_workspace_push_module_info(L, ws, moduleName);
    lua_setfield(L, -2, "module");
    analysis_workspace_push_stats(L, ws->frontend->stats);
    lua_setfield(L, -2, "stats");
}

static std::vector<Luau::ModuleName> analysis_workspace_mark_dirty(
    AnalysisWorkspace* ws, const Luau::ModuleName& moduleName) {
    std::vector<Luau::ModuleName> dirtyModules;
    ws->frontend->markDirty(moduleName, &dirtyModules);
    if (dirtyModules.empty()) {
        dirtyModules.push_back(moduleName);
    }
    ws->seenModules.insert(moduleName);
    return dirtyModules;
}

static void analysis_workspace_dtor(lua_State*, void* ud) {
    auto* ws = static_cast<AnalysisWorkspace*>(ud);
    ws->~AnalysisWorkspace();
}

static int analysis_workspace_checkFile(lua_State* L) {
    AnalysisWorkspace* ws = analysis_check_workspace(L, 1);
    std::string moduleName = analysis_workspace_module_name_arg(L, 2);
    bool annotate = false;
    bool accumulateNested = true;
    if (lua_istable(L, 3)) {
        lua_getfield(L, 3, "annotate");
        if (lua_isboolean(L, -1)) annotate = lua_toboolean(L, -1) != 0;
        lua_pop(L, 1);
        accumulateNested = parse_accumulate_nested_opt(L, 3, accumulateNested);
    }

    AnalysisCancellationScope cancellation;
    Luau::FrontendOptions opts = ws->checkOptions;
    opts.retainFullTypeGraphs = opts.retainFullTypeGraphs || annotate;
    cancellation.apply(opts);

    Luau::CheckResult cr;
    std::string crashMessage;
    bool checkOk = true;
    try {
        checkOk = analysis_safe_check(*ws->frontend, moduleName.c_str(), opts, accumulateNested, cr,
                                      crashMessage);
        ws->seenModules.insert(moduleName);
    } catch (const std::exception& ex) {
        checkOk = false;
        crashMessage = ex.what();
    } catch (...) {
        checkOk = false;
        crashMessage = "internal Luau checker fault";
    }

    analysis_throw_if_cancelled(L, cancellation);
    analysis_push_check_result(L, *ws->frontend, moduleName.c_str(), cr, checkOk, crashMessage,
                               annotate);
    return 1;
}

static int analysis_workspace_typeAt(lua_State* L) {
    AnalysisWorkspace* ws = analysis_check_workspace(L, 1);
    std::string moduleName = analysis_workspace_module_name_arg(L, 2);
    int line = (int)luaL_checkinteger(L, 3);
    int col = (int)luaL_checkinteger(L, 4);
    bool detailed = false;
    if (lua_istable(L, 5)) {
        lua_getfield(L, 5, "detailed");
        if (lua_isboolean(L, -1)) detailed = lua_toboolean(L, -1) != 0;
        lua_pop(L, 1);
    }

    AnalysisCancellationScope cancellation;
    Luau::FrontendOptions opts = ws->checkOptions;
    opts.retainFullTypeGraphs = true;
    cancellation.apply(opts);
    analysis_workspace_mark_dirty_if_graph_missing(ws, moduleName);
    std::string crashMessage;
    if (!analysis_safe_check(*ws->frontend, moduleName.c_str(), opts, crashMessage)) {
        analysis_throw_if_cancelled(L, cancellation);
        lua_pushnil(L);
        return 1;
    }
    analysis_throw_if_cancelled(L, cancellation);
    ws->seenModules.insert(moduleName);

    Luau::SourceModule* sm = ws->frontend->getSourceModule(moduleName);
    Luau::ModulePtr m = ws->frontend->moduleResolver.getModule(moduleName);
    if (!sm || !m) {
        lua_pushnil(L);
        return 1;
    }

    Luau::Position pos{ (unsigned)(line - 1), (unsigned)(col - 1) };
    if (analysis_push_type_at_from_checked_module(L, *m, *sm, pos, detailed)) return 1;

    lua_pushnil(L);
    return 1;
}

static int analysis_workspace_typeofModule(lua_State* L) {
    AnalysisWorkspace* ws = analysis_check_workspace(L, 1);
    std::string moduleName = analysis_workspace_module_name_arg(L, 2);
    bool detailed = false;
    if (lua_istable(L, 3)) {
        lua_getfield(L, 3, "detailed");
        if (lua_isboolean(L, -1)) detailed = lua_toboolean(L, -1) != 0;
        lua_pop(L, 1);
    }

    AnalysisCancellationScope cancellation;
    Luau::FrontendOptions opts = ws->checkOptions;
    opts.retainFullTypeGraphs = detailed;
    cancellation.apply(opts);
    if (opts.retainFullTypeGraphs) analysis_workspace_mark_dirty_if_graph_missing(ws, moduleName);
    std::string crashMessage;
    if (!analysis_safe_check(*ws->frontend, moduleName.c_str(), opts, crashMessage)) {
        analysis_throw_if_cancelled(L, cancellation);
        lua_pushnil(L);
        return 1;
    }
    analysis_throw_if_cancelled(L, cancellation);
    ws->seenModules.insert(moduleName);

    Luau::ModulePtr m = ws->frontend->moduleResolver.getModule(moduleName);
    if (!analysis_push_typeof_module_result(L, *ws->frontend, m, detailed)) {
        lua_pushnil(L);
    }
    return 1;
}

static int analysis_workspace_autocomplete(lua_State* L) {
    AnalysisWorkspace* ws = analysis_check_workspace(L, 1);
    std::string moduleName = analysis_workspace_module_name_arg(L, 2);
    int line = (int)luaL_checkinteger(L, 3);
    int col = (int)luaL_checkinteger(L, 4);
    bool detailed = false;
    if (lua_istable(L, 5)) {
        lua_getfield(L, 5, "detailed");
        if (lua_isboolean(L, -1)) detailed = lua_toboolean(L, -1) != 0;
        lua_pop(L, 1);
    }

    AnalysisCancellationScope cancellation;
    Luau::FrontendOptions opts = ws->checkOptions;
    opts.retainFullTypeGraphs = true;
    opts.forAutocomplete = true;
    cancellation.apply(opts);
    analysis_workspace_mark_dirty_if_graph_missing(ws, moduleName);
    std::string crashMessage;
    if (!analysis_safe_check(*ws->frontend, moduleName.c_str(), opts, crashMessage)) {
        analysis_throw_if_cancelled(L, cancellation);
        lua_createtable(L, 0, 2);
        lua_pushstring(L, "Unknown");
        lua_setfield(L, -2, "context");
        lua_createtable(L, 0, 0);
        lua_setfield(L, -2, "entries");
        return 1;
    }
    analysis_throw_if_cancelled(L, cancellation);
    ws->seenModules.insert(moduleName);

    Luau::Position pos{ (unsigned)(line - 1), (unsigned)(col - 1) };
    Luau::AutocompleteResult acResult = Luau::autocomplete(*ws->frontend, moduleName, pos, nullptr);
    analysis_push_autocomplete_result(L, acResult, detailed);
    return 1;
}

static int analysis_workspace_moduleName(lua_State* L) {
    std::string moduleName = analysis_workspace_module_name_arg(L, 2);
    lua_pushlstring(L, moduleName.data(), moduleName.size());
    return 1;
}

static int analysis_workspace_setSource(lua_State* L) {
    AnalysisWorkspace* ws = analysis_check_workspace(L, 1);
    std::string moduleName = analysis_workspace_module_name_arg(L, 2);
    size_t sourceLen = 0;
    const char* source = luaL_checklstring(L, 3, &sourceLen);

    ws->fileResolver.managedSources[moduleName] = std::string(source, sourceLen);
    std::vector<Luau::ModuleName> dirtyModules = analysis_workspace_mark_dirty(ws, moduleName);
    analysis_workspace_push_dirty_modules(L, dirtyModules);
    return 1;
}

static int analysis_workspace_clearSource(lua_State* L) {
    AnalysisWorkspace* ws = analysis_check_workspace(L, 1);
    std::string moduleName = analysis_workspace_module_name_arg(L, 2);

    ws->fileResolver.managedSources.erase(moduleName);
    std::vector<Luau::ModuleName> dirtyModules = analysis_workspace_mark_dirty(ws, moduleName);
    analysis_workspace_push_dirty_modules(L, dirtyModules);
    return 1;
}

static int analysis_workspace_parseFile(lua_State* L) {
    AnalysisWorkspace* ws = analysis_check_workspace(L, 1);
    std::string moduleName = analysis_workspace_module_name_arg(L, 2);

    try {
        ws->frontend->parse(moduleName);
        ws->seenModules.insert(moduleName);
        analysis_workspace_push_parse_result(L, ws, moduleName);
        return 1;
    } catch (const std::exception& ex) {
        lua_createtable(L, 0, 3);
        lua_pushboolean(L, false);
        lua_setfield(L, -2, "ok");
        lua_pushstring(L, ex.what());
        lua_setfield(L, -2, "error");
        lua_pushlstring(L, moduleName.data(), moduleName.size());
        lua_setfield(L, -2, "moduleName");
        return 1;
    } catch (...) {
        lua_createtable(L, 0, 3);
        lua_pushboolean(L, false);
        lua_setfield(L, -2, "ok");
        lua_pushstring(L, "internal Luau parser fault");
        lua_setfield(L, -2, "error");
        lua_pushlstring(L, moduleName.data(), moduleName.size());
        lua_setfield(L, -2, "moduleName");
        return 1;
    }
}

static int analysis_workspace_parseFiles(lua_State* L) {
    AnalysisWorkspace* ws = analysis_check_workspace(L, 1);
    luaL_checktype(L, 2, LUA_TTABLE);

    std::vector<Luau::ModuleName> moduleNames;
    int n = (int)lua_objlen(L, 2);
    moduleNames.reserve(n);
    for (int i = 1; i <= n; i++) {
        lua_rawgeti(L, 2, i);
        std::string moduleName = analysis_canonical_file_path(luaL_checkstring(L, -1));
        lua_pop(L, 1);
        moduleNames.push_back(moduleName);
    }

    try {
        ws->frontend->parseModules(moduleNames);
        for (const Luau::ModuleName& moduleName : moduleNames) {
            ws->seenModules.insert(moduleName);
        }

        lua_createtable(L, 0, 3);
        lua_pushboolean(L, true);
        lua_setfield(L, -2, "ok");
        analysis_workspace_push_module_name_list(L, moduleNames);
        lua_setfield(L, -2, "modules");
        analysis_workspace_push_stats(L, ws->frontend->stats);
        lua_setfield(L, -2, "stats");
        return 1;
    } catch (const std::exception& ex) {
        lua_createtable(L, 0, 2);
        lua_pushboolean(L, false);
        lua_setfield(L, -2, "ok");
        lua_pushstring(L, ex.what());
        lua_setfield(L, -2, "error");
        return 1;
    } catch (...) {
        lua_createtable(L, 0, 2);
        lua_pushboolean(L, false);
        lua_setfield(L, -2, "ok");
        lua_pushstring(L, "internal Luau parser fault");
        lua_setfield(L, -2, "error");
        return 1;
    }
}

static int analysis_workspace_moduleInfo(lua_State* L) {
    AnalysisWorkspace* ws = analysis_check_workspace(L, 1);
    std::string moduleName = analysis_workspace_module_name_arg(L, 2);
    analysis_workspace_push_module_info(L, ws, moduleName);
    return 1;
}

static int analysis_workspace_knownModules(lua_State* L) {
    AnalysisWorkspace* ws = analysis_check_workspace(L, 1);
    std::unordered_set<Luau::ModuleName> seen;
    std::vector<Luau::ModuleName> modules;

    auto add = [&](const Luau::ModuleName& moduleName) {
        if (seen.insert(moduleName).second) {
            modules.push_back(moduleName);
        }
    };

    for (const auto& [moduleName, _] : ws->frontend->sourceNodes) add(moduleName);
    for (const auto& [moduleName, _] : ws->fileResolver.managedSources) add(moduleName);
    for (const std::string& moduleName : ws->seenModules) add(moduleName);

    std::sort(modules.begin(), modules.end());
    analysis_workspace_push_module_name_list(L, modules);
    return 1;
}

static int analysis_workspace_dependencies(lua_State* L) {
    AnalysisWorkspace* ws = analysis_check_workspace(L, 1);
    std::string moduleName = analysis_workspace_module_name_arg(L, 2);

    auto it = ws->frontend->sourceNodes.find(moduleName);
    if (it == ws->frontend->sourceNodes.end() || !it->second) {
        lua_createtable(L, 0, 0);
        return 1;
    }

    analysis_workspace_push_module_name_list(L, it->second->requireSet);
    return 1;
}

static int analysis_workspace_dependents(lua_State* L) {
    AnalysisWorkspace* ws = analysis_check_workspace(L, 1);
    std::string moduleName = analysis_workspace_module_name_arg(L, 2);

    auto it = ws->frontend->sourceNodes.find(moduleName);
    if (it == ws->frontend->sourceNodes.end() || !it->second) {
        lua_createtable(L, 0, 0);
        return 1;
    }

    analysis_workspace_push_module_name_list(L, it->second->dependents);
    return 1;
}

static int analysis_workspace_stats(lua_State* L) {
    AnalysisWorkspace* ws = analysis_check_workspace(L, 1);
    analysis_workspace_push_stats(L, ws->frontend->stats);
    return 1;
}

static int analysis_workspace_clearStats(lua_State* L) {
    AnalysisWorkspace* ws = analysis_check_workspace(L, 1);
    ws->frontend->clearStats();
    return 0;
}

static int analysis_workspace_markDirty(lua_State* L) {
    AnalysisWorkspace* ws = analysis_check_workspace(L, 1);
    std::string moduleName = analysis_workspace_module_name_arg(L, 2);
    std::vector<Luau::ModuleName> dirtyModules = analysis_workspace_mark_dirty(ws, moduleName);
    analysis_workspace_push_dirty_modules(L, dirtyModules);
    return 1;
}

static int analysis_workspace_markAllDirty(lua_State* L) {
    AnalysisWorkspace* ws = analysis_check_workspace(L, 1);
    std::vector<Luau::ModuleName> allDirtyModules;
    for (const std::string& moduleName : ws->seenModules) {
        std::vector<Luau::ModuleName> dirtyModules;
        ws->frontend->markDirty(moduleName, &dirtyModules);
        allDirtyModules.insert(allDirtyModules.end(), dirtyModules.begin(), dirtyModules.end());
    }
    analysis_workspace_push_dirty_modules(L, allDirtyModules);
    return 1;
}

static int analysis_workspace_clearConfigCache(lua_State* L) {
    AnalysisWorkspace* ws = analysis_check_workspace(L, 1);
    ws->configResolver.clearCache();
    if (lua_toboolean(L, 2)) {
        std::vector<Luau::ModuleName> allDirtyModules;
        for (const std::string& moduleName : ws->seenModules) {
            std::vector<Luau::ModuleName> dirtyModules;
            ws->frontend->markDirty(moduleName, &dirtyModules);
            allDirtyModules.insert(allDirtyModules.end(), dirtyModules.begin(), dirtyModules.end());
        }
        analysis_workspace_push_dirty_modules(L, allDirtyModules);
        return 1;
    }
    return 0;
}

static int analysis_workspace_reconfigure(lua_State* L) {
    AnalysisWorkspace* ws = analysis_check_workspace(L, 1);
    Luau::Mode mode = parse_mode_opt(L, 2, ws->mode);
    std::optional<Luau::SolverMode> solverMode = parse_solver_opt(L, 2);
    if (!solverMode) solverMode = ws->solverMode;
    bool retainFullTypeGraphs =
        analysis_bool_field(L, 2, "retainFullTypeGraphs", ws->checkOptions.retainFullTypeGraphs);

    if (solverMode && *solverMode == Luau::SolverMode::New) analysis_apply_new_solver_flags();

    ws->mode = mode;
    ws->solverMode = solverMode;
    ws->checkOptions.retainFullTypeGraphs = retainFullTypeGraphs;
    ws->checkOptions.runLintChecks = true;
    ws->configResolver.defaultMode = mode;
    ws->configResolver.clearCache();
    analysis_workspace_rebuild_frontend(ws);
    return 0;
}

static int analysis_workspace_loadDefinitions(lua_State* L) {
    AnalysisWorkspace* ws = analysis_check_workspace(L, 1);
    luaL_checktype(L, 2, LUA_TTABLE);
    int n = (int)lua_objlen(L, 2);
    for (int i = 1; i <= n; ++i) {
        lua_rawgeti(L, 2, i);
        std::string source;
        std::string name = "@workspace-def" + std::to_string(ws->definitions.size() + 1);
        if (lua_isstring(L, -1)) {
            size_t len = 0;
            const char* s = lua_tolstring(L, -1, &len);
            source.assign(s, len);
        } else if (lua_istable(L, -1)) {
            lua_getfield(L, -1, "source");
            size_t len = 0;
            const char* s = luaL_checklstring(L, -1, &len);
            source.assign(s, len);
            lua_pop(L, 1);

            lua_getfield(L, -1, "name");
            if (lua_isstring(L, -1)) name = lua_tostring(L, -1);
            lua_pop(L, 1);
        } else {
            lua_pop(L, 1);
            luaL_error(L,
                       "definition entry must be a string or { source = string, name = string? }");
        }

        ws->definitions.emplace_back(name, source);
        AnalysisLoadedDefinition state;
        load_workspace_definition(*ws->frontend, source, name, &state);
        ws->loadedDefinitions.push_back(std::move(state));
        lua_pop(L, 1);
    }
    ws->frontend->clearStats();
    return 0;
}

static int analysis_workspace_replaceDefinitions(lua_State* L) {
    AnalysisWorkspace* ws = analysis_check_workspace(L, 1);
    ws->definitions.clear();
    luaL_checktype(L, 2, LUA_TTABLE);
    int n = (int)lua_objlen(L, 2);
    for (int i = 1; i <= n; ++i) {
        lua_rawgeti(L, 2, i);
        std::string source;
        std::string name = "@workspace-def" + std::to_string(ws->definitions.size() + 1);
        if (lua_isstring(L, -1)) {
            size_t len = 0;
            const char* s = lua_tolstring(L, -1, &len);
            source.assign(s, len);
        } else if (lua_istable(L, -1)) {
            lua_getfield(L, -1, "source");
            size_t len = 0;
            const char* s = luaL_checklstring(L, -1, &len);
            source.assign(s, len);
            lua_pop(L, 1);

            lua_getfield(L, -1, "name");
            if (lua_isstring(L, -1)) name = lua_tostring(L, -1);
            lua_pop(L, 1);
        } else {
            lua_pop(L, 1);
            luaL_error(L,
                       "definition entry must be a string or { source = string, name = string? }");
        }
        ws->definitions.emplace_back(std::move(name), std::move(source));
        lua_pop(L, 1);
    }
    analysis_workspace_rebuild_frontend(ws);
    return 0;
}

static int analysis_workspace_definitionAt(lua_State* L);

static int analysis_workspace_typeDefinitionAt(lua_State* L) {
    lua_createtable(L, 0, 1);
    lua_pushboolean(L, true);
    lua_setfield(L, -2, "typeDefinition");
    lua_replace(L, 5);
    return analysis_workspace_definitionAt(L);
}

static int analysis_workspace_definitionPackages(lua_State* L) {
    AnalysisWorkspace* ws = analysis_check_workspace(L, 1);
    lua_createtable(L, (int)ws->definitions.size(), 0);
    for (size_t i = 0; i < ws->definitions.size(); ++i) {
        lua_createtable(L, 0, 2);
        lua_pushlstring(L, ws->definitions[i].first.data(), ws->definitions[i].first.size());
        lua_setfield(L, -2, "name");
        lua_pushinteger(L, (lua_Integer)ws->definitions[i].second.size());
        lua_setfield(L, -2, "size");
        lua_pushboolean(
            L, i < ws->loadedDefinitions.size() && ws->loadedDefinitions[i].module != nullptr);
        lua_setfield(L, -2, "loaded");
        lua_rawseti(L, -2, (int)(i + 1));
    }
    return 1;
}

static int analysis_workspace_modulePath(lua_State* L) {
    AnalysisWorkspace* ws = analysis_check_workspace(L, 1);
    std::string moduleName = luaL_checkstring(L, 2);
    std::string readable = ws->frontend->fileResolver->getHumanReadableModuleName(moduleName);
    if (readable.empty()) readable = moduleName;
    lua_pushlstring(L, readable.data(), readable.size());
    return 1;
}

static int analysis_workspace_cancelActive(lua_State* L) {
    Luau::FrontendCancellationToken* token =
        g_active_analysis_cancellation_token.load(std::memory_order_acquire);
    if (token) {
        token->cancel();
        lua_pushboolean(L, true);
    } else {
        lua_pushboolean(L, false);
    }
    return 1;
}

static int analysis_workspace_completionInfo(lua_State* L) {
    AnalysisWorkspace* ws = analysis_check_workspace(L, 1);
    std::string moduleName = analysis_workspace_module_name_arg(L, 2);
    Luau::Position pos = analysis_position_arg(L, 3, 4);
    bool detailed = analysis_bool_field(L, 5, "detailed", true);

    Luau::SourceModule* sm = nullptr;
    Luau::ModulePtr m;
    if (!analysis_workspace_check_for_query(L, ws, moduleName, true, true, sm, m)) {
        lua_pushnil(L);
        return 1;
    }

    Luau::AutocompleteResult acResult = Luau::autocomplete(*ws->frontend, moduleName, pos, nullptr);
    analysis_push_autocomplete_result(L, acResult, detailed);
    return 1;
}

static void analysis_push_symbol_result(
    lua_State* L, Luau::Frontend& frontend, const Luau::ModuleName& moduleName, const char* kind,
    const char* name, const Luau::Location& location, std::optional<Luau::TypeId> type,
    std::optional<std::string> documentationSymbol = std::nullopt) {
    lua_createtable(L, 0, 8);
    lua_pushstring(L, kind);
    lua_setfield(L, -2, "kind");
    if (name) {
        lua_pushstring(L, name);
        lua_setfield(L, -2, "name");
    }
    analysis_push_module_location(L, frontend, moduleName, location);
    lua_setfield(L, -2, "target");
    if (type) {
        Luau::ToStringOptions o = analysis_type_to_string_options();
        std::string display = Luau::toString(*type, o);
        lua_pushlstring(L, display.data(), display.size());
        lua_setfield(L, -2, "type");
        AnalysisTypeSerdeCtx ctx;
        analysis_push_type_id(L, *type, ctx, 0);
        lua_setfield(L, -2, "typeDetail");
        if (!documentationSymbol) {
            documentationSymbol = Luau::follow(*type)->documentationSymbol;
        }
    }
    if (documentationSymbol) {
        lua_pushlstring(L, documentationSymbol->data(), documentationSymbol->size());
        lua_setfield(L, -2, "documentationSymbol");
    }
}

static int analysis_workspace_symbolAt(lua_State* L) {
    AnalysisWorkspace* ws = analysis_check_workspace(L, 1);
    std::string moduleName = analysis_workspace_module_name_arg(L, 2);
    Luau::Position pos = analysis_position_arg(L, 3, 4);
    bool forAutocomplete = analysis_bool_field(L, 5, "forAutocomplete", true);

    Luau::SourceModule* sm = nullptr;
    Luau::ModulePtr m;
    if (!analysis_workspace_check_for_query(L, ws, moduleName, forAutocomplete, true, sm, m)) {
        lua_pushnil(L);
        return 1;
    }

    if (auto binding = Luau::findBindingAtPosition(*m, *sm, pos)) {
        analysis_push_symbol_result(L, *ws->frontend, moduleName, "binding", nullptr,
                                    binding->location, binding->typeId,
                                    binding->documentationSymbol);
        return 1;
    }

    Luau::ExprOrLocal exprOrLocal = Luau::findExprOrLocalAtPosition(*sm, pos);
    if (Luau::AstLocal* local = exprOrLocal.getLocal()) {
        auto scope = Luau::findScopeAtPosition(*m, pos);
        std::optional<Luau::TypeId> ty = scope ? scope->lookup(local) : std::nullopt;
        analysis_push_symbol_result(L, *ws->frontend, moduleName, "local", local->name.value,
                                    local->location, ty);
        return 1;
    }

    if (Luau::AstExpr* expr = exprOrLocal.getExpr()) {
        std::optional<Luau::AstName> name = exprOrLocal.getName();
        std::optional<Luau::TypeId> ty;
        if (auto found = m->astTypes.find(expr)) ty = *found;
        analysis_push_symbol_result(L, *ws->frontend, moduleName, "expression",
                                    name ? name->value : nullptr, expr->location, ty);
        return 1;
    }

    if (Luau::AstNode* node = analysis_find_node_or_type_at_position(*sm, pos, true)) {
        if (auto typeRef = node->as<Luau::AstTypeReference>()) {
            auto scope = Luau::findScopeAtPosition(*m, pos);
            std::optional<Luau::TypeFun> typeFun;
            if (scope) {
                if (typeRef->prefix)
                    typeFun =
                        scope->lookupImportedType(typeRef->prefix->value, typeRef->name.value);
                else
                    typeFun = scope->lookupType(typeRef->name.value);
            }
            analysis_push_symbol_result(
                L, *ws->frontend, moduleName, "type", typeRef->name.value, typeRef->nameLocation,
                typeFun ? std::optional<Luau::TypeId>(typeFun->type) : std::nullopt);
            return 1;
        }
    }

    lua_pushnil(L);
    return 1;
}

static int analysis_workspace_hoverInfo(lua_State* L) {
    AnalysisWorkspace* ws = analysis_check_workspace(L, 1);
    std::string moduleName = analysis_workspace_module_name_arg(L, 2);
    Luau::Position pos = analysis_position_arg(L, 3, 4);
    bool forAutocomplete = analysis_bool_field(L, 5, "forAutocomplete", true);

    Luau::SourceModule* sm = nullptr;
    Luau::ModulePtr m;
    if (!analysis_workspace_check_for_query(L, ws, moduleName, forAutocomplete, true, sm, m)) {
        lua_pushnil(L);
        return 1;
    }

    if (Luau::isWithinComment(*sm, pos)) {
        lua_pushnil(L);
        return 1;
    }

    lua_createtable(L, 0, 5);
    if (analysis_push_type_at_from_checked_module(L, *m, *sm, pos, true)) {
        lua_setfield(L, -2, "type");
    }
    if (auto doc = Luau::getDocumentationSymbolAtPosition(*sm, *m, pos)) {
        std::string symbol = std::string(*doc);
        lua_pushlstring(L, symbol.data(), symbol.size());
        lua_setfield(L, -2, "documentationSymbol");
    }
    if (Luau::AstNode* node = analysis_find_node_or_type_at_position(*sm, pos, true)) {
        analysis_push_location(L, node->location);
        lua_setfield(L, -2, "location");
    }
    return 1;
}

static int analysis_workspace_definitionAt(lua_State* L) {
    AnalysisWorkspace* ws = analysis_check_workspace(L, 1);
    std::string moduleName = analysis_workspace_module_name_arg(L, 2);
    Luau::Position pos = analysis_position_arg(L, 3, 4);
    bool typeDefinition = analysis_bool_field(L, 5, "typeDefinition", false);

    Luau::SourceModule* sm = nullptr;
    Luau::ModulePtr m;
    if (!analysis_workspace_check_for_query(L, ws, moduleName, true, true, sm, m)) {
        lua_createtable(L, 0, 0);
        return 1;
    }

    std::vector<std::pair<Luau::ModuleName, Luau::Location>> results;
    if (!typeDefinition) {
        if (auto binding = Luau::findBindingAtPosition(*m, *sm, pos)) {
            if (!(binding->location.begin == Luau::Position{ 0, 0 } &&
                  binding->location.end == Luau::Position{ 0, 0 })) {
                results.push_back({ moduleName, binding->location });
            }
        }
    }

    if (results.empty()) {
        if (auto ty = Luau::findTypeAtPosition(*m, *sm, pos)) {
            auto loc = analysis_type_definition_location(*ty);
            auto defModule = analysis_type_definition_module(*ty).value_or(moduleName);
            if (loc) results.push_back({ defModule, *loc });
        }
    }

    if (results.empty()) {
        if (Luau::AstNode* node = analysis_find_node_or_type_at_position(*sm, pos, true)) {
            if (auto typeRef = node->as<Luau::AstTypeReference>()) {
                auto scope = Luau::findScopeAtPosition(*m, pos);
                if (scope) {
                    if (typeRef->prefix) {
                        if (auto imported = scope->importedModules.find(typeRef->prefix->value);
                            imported != scope->importedModules.end()) {
                            if (Luau::ModulePtr importedModule =
                                    ws->frontend->moduleResolver.getModule(imported->second)) {
                                auto it =
                                    importedModule->exportedTypeBindings.find(typeRef->name.value);
                                if (it != importedModule->exportedTypeBindings.end() &&
                                    it->second.definitionLocation)
                                    results.push_back(
                                        { imported->second, *it->second.definitionLocation });
                            }
                        }
                    } else if (auto typeFun = scope->lookupType(typeRef->name.value);
                               typeFun && typeFun->definitionLocation) {
                        results.push_back({ moduleName, *typeFun->definitionLocation });
                    }
                }
            }
        }
    }

    lua_createtable(L, (int)results.size(), 0);
    for (size_t i = 0; i < results.size(); ++i) {
        analysis_push_module_location(L, *ws->frontend, results[i].first, results[i].second);
        lua_rawseti(L, -2, (int)(i + 1));
    }
    return 1;
}

static int analysis_workspace_resolveRequireAt(lua_State* L) {
    AnalysisWorkspace* ws = analysis_check_workspace(L, 1);
    std::string moduleName = analysis_workspace_module_name_arg(L, 2);
    Luau::Position pos = analysis_position_arg(L, 3, 4);

    Luau::SourceModule* sm = nullptr;
    Luau::ModulePtr m;
    if (!analysis_workspace_check_for_query(L, ws, moduleName, false, false, sm, m)) {
        lua_pushnil(L);
        return 1;
    }

    std::vector<Luau::AstNode*> ancestry = Luau::findAstAncestryOfPosition(*sm, pos);
    for (auto it = ancestry.rbegin(); it != ancestry.rend(); ++it) {
        if (auto call = (*it)->as<Luau::AstExprCall>()) {
            if (auto func = call->func->as<Luau::AstExprGlobal>();
                func && func->name == "require" && call->args.size == 1) {
                if (auto info = ws->frontend->moduleResolver.resolveModuleInfo(moduleName, *call)) {
                    lua_createtable(L, 0, 4);
                    lua_pushlstring(L, info->name.data(), info->name.size());
                    lua_setfield(L, -2, "moduleName");
                    std::string readable =
                        ws->frontend->fileResolver->getHumanReadableModuleName(info->name);
                    if (!readable.empty()) {
                        lua_pushlstring(L, readable.data(), readable.size());
                        lua_setfield(L, -2, "humanReadableName");
                    }
                    analysis_push_location(L, call->args.data[0]->location);
                    lua_setfield(L, -2, "requireLocation");
                    return 1;
                }
            }
        }
    }

    lua_pushnil(L);
    return 1;
}

static int analysis_workspace_referencesAt(lua_State* L) {
    AnalysisWorkspace* ws = analysis_check_workspace(L, 1);
    std::string moduleName = analysis_workspace_module_name_arg(L, 2);
    Luau::Position pos = analysis_position_arg(L, 3, 4);
    bool includeDeclaration = analysis_bool_field(L, 5, "includeDeclaration", true);

    Luau::SourceModule* sm = nullptr;
    Luau::ModulePtr m;
    if (!analysis_workspace_check_for_query(L, ws, moduleName, true, true, sm, m)) {
        lua_createtable(L, 0, 0);
        return 1;
    }

    std::vector<Luau::Location> locations;
    Luau::ExprOrLocal exprOrLocal = Luau::findExprOrLocalAtPosition(*sm, pos);
    if (Luau::AstLocal* local = exprOrLocal.getLocal()) {
        AnalysisFindSymbolReferences finder{ Luau::Symbol(local) };
        sm->root->visit(&finder);
        locations = std::move(finder.result);
    } else if (Luau::AstExpr* expr = exprOrLocal.getExpr()) {
        if (auto localExpr = expr->as<Luau::AstExprLocal>()) {
            AnalysisFindSymbolReferences finder{ Luau::Symbol(localExpr->local) };
            sm->root->visit(&finder);
            locations = std::move(finder.result);
        } else if (auto globalExpr = expr->as<Luau::AstExprGlobal>()) {
            AnalysisFindSymbolReferences finder{ Luau::Symbol(globalExpr->name) };
            sm->root->visit(&finder);
            locations = std::move(finder.result);
        }
    }

    if (locations.empty()) {
        if (Luau::AstNode* node = analysis_find_node_or_type_at_position(*sm, pos, true)) {
            if (auto typeRef = node->as<Luau::AstTypeReference>()) {
                AnalysisFindTypeReferences finder{ typeRef->name.value,
                                                   typeRef->prefix ? std::optional<Luau::Name>(
                                                                         typeRef->prefix->value)
                                                                   : std::nullopt };
                sm->root->visit(&finder);
                locations = std::move(finder.result);
            }
        }
    }

    if (!includeDeclaration && !locations.empty()) {
        locations.erase(
            std::remove_if(locations.begin(), locations.end(),
                           [&](const Luau::Location& loc) { return loc.containsClosed(pos); }),
            locations.end());
    }

    analysis_push_location_array(L, *ws->frontend, moduleName, locations);
    return 1;
}

static int analysis_workspace_renameInfo(lua_State* L) {
    AnalysisWorkspace* ws = analysis_check_workspace(L, 1);
    std::string moduleName = analysis_workspace_module_name_arg(L, 2);
    Luau::Position pos = analysis_position_arg(L, 3, 4);

    Luau::SourceModule* sm = nullptr;
    Luau::ModulePtr m;
    if (!analysis_workspace_check_for_query(L, ws, moduleName, true, true, sm, m)) {
        lua_pushnil(L);
        return 1;
    }

    Luau::ExprOrLocal exprOrLocal = Luau::findExprOrLocalAtPosition(*sm, pos);
    if (auto name = exprOrLocal.getName()) {
        lua_createtable(L, 0, 4);
        lua_pushboolean(L, true);
        lua_setfield(L, -2, "canRename");
        lua_pushstring(L, name->value);
        lua_setfield(L, -2, "name");
        if (auto loc = exprOrLocal.getLocation()) {
            analysis_push_location(L, *loc);
            lua_setfield(L, -2, "range");
        }
        lua_pushboolean(L,
                        exprOrLocal.getExpr() && exprOrLocal.getExpr()->is<Luau::AstExprGlobal>());
        lua_setfield(L, -2, "global");
        return 1;
    }

    lua_pushnil(L);
    return 1;
}

static void analysis_push_function_signature(lua_State* L, Luau::TypeId ty,
                                             const Luau::FunctionType* ftv, Luau::ScopePtr scope) {
    Luau::ToStringOptions opts = analysis_type_to_string_options();
    opts.scope = scope;
    std::string label = Luau::toString(ty, opts);
    lua_createtable(L, 0, 5);
    lua_pushlstring(L, label.data(), label.size());
    lua_setfield(L, -2, "label");
    lua_createtable(L, (int)ftv->argNames.size(), 0);
    for (size_t i = 0; i < ftv->argNames.size(); ++i) {
        lua_createtable(L, 0, 2);
        if (ftv->argNames[i]) {
            lua_pushlstring(L, ftv->argNames[i]->name.data(), ftv->argNames[i]->name.size());
            lua_setfield(L, -2, "name");
            analysis_push_location(L, ftv->argNames[i]->location);
            lua_setfield(L, -2, "location");
        }
        lua_rawseti(L, -2, (int)(i + 1));
    }
    lua_setfield(L, -2, "parameters");
    if (ftv->definition) {
        if (ftv->definition->definitionModuleName) {
            lua_pushlstring(L, ftv->definition->definitionModuleName->data(),
                            ftv->definition->definitionModuleName->size());
            lua_setfield(L, -2, "definitionModuleName");
        }
        analysis_push_location(L, ftv->definition->definitionLocation);
        lua_setfield(L, -2, "definitionLocation");
    }
    AnalysisTypeSerdeCtx ctx;
    analysis_push_type_id(L, ty, ctx, 0);
    lua_setfield(L, -2, "typeDetail");
}

static int analysis_workspace_signatureHelp(lua_State* L) {
    AnalysisWorkspace* ws = analysis_check_workspace(L, 1);
    std::string moduleName = analysis_workspace_module_name_arg(L, 2);
    Luau::Position pos = analysis_position_arg(L, 3, 4);

    Luau::SourceModule* sm = nullptr;
    Luau::ModulePtr m;
    if (!analysis_workspace_check_for_query(L, ws, moduleName, true, true, sm, m)) {
        lua_pushnil(L);
        return 1;
    }

    Luau::AstExprCall* call = nullptr;
    std::vector<Luau::AstNode*> ancestry = Luau::findAstAncestryOfPosition(*sm, pos);
    for (auto it = ancestry.rbegin(); it != ancestry.rend(); ++it) {
        if ((call = (*it)->as<Luau::AstExprCall>())) break;
    }
    if (!call) {
        lua_pushnil(L);
        return 1;
    }

    int activeParameter = 0;
    for (size_t i = 0; i < call->args.size; ++i) {
        if (call->args.data[i]->location.end <= pos) activeParameter = (int)i + 1;
    }

    auto scope = Luau::findScopeAtPosition(*m, pos);
    lua_createtable(L, 0, 4);
    lua_pushinteger(L, activeParameter);
    lua_setfield(L, -2, "activeParameter");
    analysis_push_location(L, call->location);
    lua_setfield(L, -2, "callLocation");
    lua_createtable(L, 0, 0);
    int n = 1;

    auto addType = [&](Luau::TypeId ty) {
        ty = Luau::follow(ty);
        if (auto ftv = Luau::get<Luau::FunctionType>(ty)) {
            analysis_push_function_signature(L, ty, ftv, scope);
            lua_rawseti(L, -2, n++);
        } else if (auto itv = Luau::get<Luau::IntersectionType>(ty)) {
            for (Luau::TypeId part : itv->parts) {
                if (auto ftv = Luau::get<Luau::FunctionType>(Luau::follow(part))) {
                    analysis_push_function_signature(L, part, ftv, scope);
                    lua_rawseti(L, -2, n++);
                }
            }
        }
    };

    if (auto ty = m->astOriginalCallTypes.find(call->func))
        addType(*ty);
    else if (auto ty = m->astTypes.find(call->func))
        addType(*ty);
    lua_setfield(L, -2, "signatures");
    return 1;
}

static bool analysis_inlay_equals_lower(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;

    for (size_t i = 0; i < a.size(); ++i) {
        unsigned char ac = static_cast<unsigned char>(a[i]);
        unsigned char bc = static_cast<unsigned char>(b[i]);
        if (std::tolower(ac) != std::tolower(bc)) return false;
    }

    return true;
}

static std::optional<std::string> analysis_inlay_argument_name(const Luau::AstExpr* expr) {
    while (auto group = expr->as<Luau::AstExprGroup>()) expr = group->expr;

    if (auto local = expr->as<Luau::AstExprLocal>()) return local->local->name.value;

    if (auto global = expr->as<Luau::AstExprGlobal>()) return global->name.value;

    if (auto index = expr->as<Luau::AstExprIndexName>()) return index->index.value;

    return std::nullopt;
}

static const Luau::FunctionType* analysis_inlay_function_type(Luau::TypeId ty) {
    ty = Luau::follow(ty);

    if (auto ftv = Luau::get<Luau::FunctionType>(ty)) return ftv;

    if (auto itv = Luau::get<Luau::IntersectionType>(ty)) {
        for (Luau::TypeId part : itv->parts) {
            if (auto ftv = Luau::get<Luau::FunctionType>(Luau::follow(part))) return ftv;
        }
    }

    return nullptr;
}

static const Luau::FunctionType* analysis_inlay_call_function_type(Luau::Module& module,
                                                                   const Luau::AstExprCall* call) {
    if (auto ty = module.astOriginalCallTypes.find(call->func)) {
        if (auto ftv = analysis_inlay_function_type(*ty)) return ftv;
    }

    if (auto ty = module.astTypes.find(call->func)) return analysis_inlay_function_type(*ty);

    return nullptr;
}

struct AnalysisInlayHintVisitor : public Luau::AstVisitor {
    lua_State* L;
    Luau::Module& module;
    int hintsIndex;
    bool facts;
    int count = 0;

    AnalysisInlayHintVisitor(lua_State* L, Luau::Module& module, int hintsIndex, bool facts)
        : L(L), module(module), hintsIndex(hintsIndex), facts(facts) {}

    void setStringField(const char* key, const std::string& value) {
        lua_pushlstring(L, value.data(), value.size());
        lua_setfield(L, -2, key);
    }

    void setBoolField(const char* key, bool value) {
        lua_pushboolean(L, value);
        lua_setfield(L, -2, key);
    }

    void pushHintAtPosition(const Luau::Position& position, const char* kind,
                            const std::string& label) {
        lua_createtable(L, 0, 3);
        analysis_push_position(L, position);
        lua_setfield(L, -2, "position");
        lua_pushstring(L, kind);
        lua_setfield(L, -2, "kind");
        lua_pushlstring(L, label.data(), label.size());
        lua_setfield(L, -2, "label");
        lua_rawseti(L, hintsIndex, ++count);
    }

    void pushHint(const Luau::Location& loc, const char* kind, const std::string& label) {
        pushHintAtPosition(loc.end, kind, label);
    }

    void pushTypeFact(const Luau::Position& position, const char* source, const std::string& name,
                      bool annotated, const std::string& type) {
        lua_createtable(L, 0, 7);
        analysis_push_position(L, position);
        lua_setfield(L, -2, "position");
        lua_pushstring(L, "Type");
        lua_setfield(L, -2, "kind");
        setStringField("label", ": " + type);
        lua_pushstring(L, source);
        lua_setfield(L, -2, "source");
        setStringField("name", name);
        setStringField("type", type);
        setBoolField("annotated", annotated);
        lua_rawseti(L, hintsIndex, ++count);
    }

    void pushCallParameterFact(const Luau::Position& position, const std::string& parameterName,
                               const std::optional<std::string>& argumentName, bool redundant) {
        lua_createtable(L, 0, 8);
        analysis_push_position(L, position);
        lua_setfield(L, -2, "position");
        lua_pushstring(L, "Parameter");
        lua_setfield(L, -2, "kind");
        setStringField("label", parameterName + ":");
        lua_pushstring(L, "callParameter");
        lua_setfield(L, -2, "source");
        setStringField("parameterName", parameterName);
        if (argumentName) setStringField("argumentName", *argumentName);
        setBoolField("redundant", redundant);
        lua_rawseti(L, hintsIndex, ++count);
    }

    bool visit(Luau::AstStatLocal* stat) override {
        if (!facts) return true;

        auto scope = Luau::findScopeAtPosition(module, stat->location.begin);
        if (!scope) return true;

        for (Luau::AstLocal* local : stat->vars) {
            if (auto ty = scope->lookup(local)) {
                Luau::ToStringOptions opts = analysis_type_to_string_options();
                opts.scope = scope;
                pushTypeFact(local->location.end, "local", local->name.value,
                             local->annotation != nullptr, Luau::toString(*ty, opts));
            }
        }

        return true;
    }

    bool visit(Luau::AstExprFunction* fn) override {
        auto scope = Luau::findScopeAtPosition(module, fn->location.begin);
        auto fnTy = module.astTypes.find(fn);
        const Luau::FunctionType* ftv = fnTy ? analysis_inlay_function_type(*fnTy) : nullptr;

        Luau::TypePackIterator argIt = ftv ? Luau::begin(ftv->argTypes) : Luau::TypePackIterator{};
        Luau::TypePackIterator argEnd = ftv ? Luau::end(ftv->argTypes) : Luau::TypePackIterator{};
        if (ftv && ftv->hasSelf && argIt != argEnd) ++argIt;

        for (Luau::AstLocal* local : fn->args) {
            std::optional<Luau::TypeId> ty;

            if (ftv && argIt != argEnd) {
                ty = *argIt;
                ++argIt;
            } else if (scope) {
                ty = scope->lookup(local);
            }

            if (ty) {
                Luau::ToStringOptions opts = analysis_type_to_string_options();
                opts.scope = scope;
                std::string type = Luau::toString(*ty, opts);
                if (facts) {
                    pushTypeFact(local->location.end, "functionParameter", local->name.value,
                                 local->annotation != nullptr, type);
                } else if (!local->annotation) {
                    pushHint(local->location, "Type", ": " + type);
                }
            }
        }

        if (ftv && fn->argLocation && !Luau::isEmpty(ftv->retTypes) &&
            (facts || !fn->returnAnnotation)) {
            Luau::ToStringOptions opts = analysis_type_to_string_options();
            opts.scope = scope;
            std::string type = Luau::toString(ftv->retTypes, opts);
            if (facts)
                pushTypeFact(fn->argLocation->end, "functionReturn", "",
                             fn->returnAnnotation != nullptr, type);
            else
                pushHintAtPosition(fn->argLocation->end, "Type", ": " + type);
        }

        return true;
    }

    bool visit(Luau::AstExprCall* call) override {
        const Luau::FunctionType* ftv = analysis_inlay_call_function_type(module, call);
        if (!ftv || ftv->argNames.empty()) return true;

        auto nameIt = ftv->argNames.begin();
        if (call->self && nameIt != ftv->argNames.end()) ++nameIt;

        for (Luau::AstExpr* arg : call->args) {
            if (nameIt == ftv->argNames.end()) break;

            if (*nameIt) {
                std::string paramName = (*nameIt)->name;
                bool redundant = false;
                std::optional<std::string> argName = analysis_inlay_argument_name(arg);

                if (argName && analysis_inlay_equals_lower(*argName, paramName)) redundant = true;

                bool createHint = facts || (paramName != "_" && !redundant);

                if (createHint) {
                    if (facts)
                        pushCallParameterFact(arg->location.begin, paramName, argName, redundant);
                    else
                        pushHintAtPosition(arg->location.begin, "Parameter", paramName + ":");
                }
            }

            ++nameIt;
        }

        return true;
    }
};

static int analysis_workspace_inlayHints(lua_State* L) {
    AnalysisWorkspace* ws = analysis_check_workspace(L, 1);
    std::string moduleName = analysis_workspace_module_name_arg(L, 2);

    Luau::SourceModule* sm = nullptr;
    Luau::ModulePtr m;
    if (!analysis_workspace_check_for_query(L, ws, moduleName, true, true, sm, m)) {
        lua_createtable(L, 0, 0);
        return 1;
    }

    lua_createtable(L, 0, 0);
    int hintsIndex = lua_absindex(L, -1);
    AnalysisInlayHintVisitor visitor{ L, *m, hintsIndex, false };
    sm->root->visit(&visitor);
    return 1;
}

static int analysis_workspace_inlayHintFacts(lua_State* L) {
    AnalysisWorkspace* ws = analysis_check_workspace(L, 1);
    std::string moduleName = analysis_workspace_module_name_arg(L, 2);

    Luau::SourceModule* sm = nullptr;
    Luau::ModulePtr m;
    if (!analysis_workspace_check_for_query(L, ws, moduleName, true, true, sm, m)) {
        lua_createtable(L, 0, 0);
        return 1;
    }

    lua_createtable(L, 0, 0);
    int hintsIndex = lua_absindex(L, -1);
    AnalysisInlayHintVisitor visitor{ L, *m, hintsIndex, true };
    sm->root->visit(&visitor);
    return 1;
}

struct AnalysisSemanticPropLookup {
    Luau::TypeId baseTableTy;
    Luau::Property property;
};

enum class AnalysisSemanticLocalInfo {
    Self,
    Parameter,
};

static std::vector<AnalysisSemanticPropLookup> analysis_lookup_prop(
    const Luau::TypeId& parentType, const Luau::Name& name,
    std::unordered_set<Luau::TypeId>& seen) {
    if (!parentType || seen.find(parentType) != seen.end()) return {};
    seen.insert(parentType);

    if (auto ctv = Luau::get<Luau::ExternType>(parentType)) {
        if (auto prop = Luau::lookupExternTypeProp(ctv, name))
            return { AnalysisSemanticPropLookup{ parentType, *prop } };
    } else if (auto tbl = Luau::get<Luau::TableType>(parentType)) {
        auto it = tbl->props.find(name);
        if (it != tbl->props.end()) return { AnalysisSemanticPropLookup{ parentType, it->second } };
    } else if (auto mt = Luau::get<Luau::MetatableType>(parentType)) {
        Luau::TypeId baseTableTy = Luau::follow(mt->table);
        if (auto mtBaseTable = Luau::get<Luau::TableType>(baseTableTy)) {
            auto it = mtBaseTable->props.find(name);
            if (it != mtBaseTable->props.end())
                return { AnalysisSemanticPropLookup{ baseTableTy, it->second } };
        }

        if (auto mtable = Luau::get<Luau::TableType>(Luau::follow(mt->metatable))) {
            auto indexIt = mtable->props.find("__index");
            if (indexIt != mtable->props.end() && indexIt->second.readTy) {
                Luau::TypeId followed = Luau::follow(*indexIt->second.readTy);
                if ((Luau::get<Luau::TableType>(followed) ||
                     Luau::get<Luau::MetatableType>(followed)) &&
                    followed != parentType)
                    return analysis_lookup_prop(followed, name, seen);
            }
        }
    } else if (auto i = Luau::get<Luau::IntersectionType>(parentType)) {
        for (Luau::TypeId ty : i->parts) {
            auto prop = analysis_lookup_prop(Luau::follow(ty), name, seen);
            if (!prop.empty()) return prop;
        }
    } else if (auto u = Luau::get<Luau::UnionType>(parentType)) {
        std::vector<AnalysisSemanticPropLookup> options;
        for (Luau::TypeId ty : u->options) {
            auto prop = analysis_lookup_prop(Luau::follow(ty), name, seen);
            options.insert(options.end(), prop.begin(), prop.end());
        }
        return options;
    }

    return {};
}

static std::vector<AnalysisSemanticPropLookup> analysis_lookup_prop(const Luau::TypeId& parentType,
                                                                    const Luau::Name& name) {
    std::unordered_set<Luau::TypeId> seen;
    return analysis_lookup_prop(parentType, name, seen);
}

static bool analysis_semantic_is_method(const Luau::FunctionType* ftv) {
    if (ftv->hasSelf) return true;
    if (!ftv->argNames.empty() && ftv->argNames[0] && ftv->argNames[0]->name == "self") return true;
    return false;
}

static bool analysis_semantic_is_method(Luau::TypeId ty) {
    auto ftv = Luau::get<Luau::FunctionType>(Luau::follow(ty));
    return ftv && analysis_semantic_is_method(ftv);
}

static bool analysis_semantic_is_overloaded_method(Luau::TypeId ty) {
    if (!Luau::get<Luau::IntersectionType>(Luau::follow(ty))) return false;
    std::vector<Luau::TypeId> parts = Luau::flattenIntersection(ty);
    return std::all_of(parts.begin(), parts.end(),
                       [](Luau::TypeId part) { return analysis_semantic_is_method(part); });
}

static const char* analysis_semantic_infer_token_type(Luau::TypeId ty, const char* base) {
    if (!ty) return base;

    Luau::TypeId followedTy = Luau::follow(ty);
    if (auto ftv = Luau::get<Luau::FunctionType>(followedTy))
        return analysis_semantic_is_method(ftv) ? "method" : "function";
    else if (Luau::get<Luau::IntersectionType>(followedTy)) {
        if (analysis_semantic_is_overloaded_method(followedTy)) return "method";
        if (Luau::isOverloadedFunction(followedTy)) return "function";
    } else if (auto ttv = Luau::get<Luau::TableType>(followedTy)) {
        if (ttv->name && ttv->name == "RBXScriptSignal") return "event";
    }

    return base;
}

static bool analysis_semantic_is_metamethod(const Luau::Name& name) {
    return name == "__index" || name == "__newindex" || name == "__call" || name == "__concat" ||
           name == "__unm" || name == "__add" || name == "__sub" || name == "__mul" ||
           name == "__div" || name == "__mod" || name == "__pow" || name == "__tostring" ||
           name == "__metatable" || name == "__eq" || name == "__lt" || name == "__le" ||
           name == "__mode" || name == "__iter" || name == "__len";
}

static void analysis_semantic_fill_builtin_globals(
    std::unordered_map<Luau::AstName, Luau::TypeId>& builtins, const Luau::AstNameTable& names,
    const Luau::ScopePtr& env) {
    Luau::ScopePtr current = env;
    while (current) {
        for (auto& [global, binding] : current->bindings) {
            Luau::AstName name = names.get(global.c_str());
            if (name.value) builtins.insert_or_assign(name, binding.typeId);
        }
        current = current->parent;
    }
}

struct AnalysisSemanticTokenVisitor : public Luau::AstVisitor {
    lua_State* L;
    Luau::Module& module;
    const std::unordered_map<Luau::AstName, Luau::TypeId>& builtinGlobals;
    int tokenIndex;
    int count = 0;
    std::unordered_map<Luau::AstLocal*, AnalysisSemanticLocalInfo> localMap;
    std::unordered_set<Luau::AstType*> syntheticTypes;

    AnalysisSemanticTokenVisitor(
        lua_State* L, Luau::Module& module,
        const std::unordered_map<Luau::AstName, Luau::TypeId>& builtinGlobals, int tokenIndex)
        : L(L), module(module), builtinGlobals(builtinGlobals), tokenIndex(tokenIndex) {}

    void pushToken(const Luau::Location& loc, const char* type, const char* name = nullptr,
                   std::initializer_list<const char*> modifiers = {}) {
        lua_createtable(L, 0, 5);
        analysis_push_location(L, loc);
        lua_setfield(L, -2, "location");
        lua_pushstring(L, type);
        lua_setfield(L, -2, "type");
        if (name) {
            lua_pushstring(L, name);
            lua_setfield(L, -2, "name");
        }
        if (modifiers.size() > 0) {
            lua_createtable(L, (int)modifiers.size(), 0);
            int i = 1;
            for (const char* modifier : modifiers) {
                lua_pushstring(L, modifier);
                lua_rawseti(L, -2, i++);
            }
            lua_setfield(L, -2, "modifiers");
        }
        lua_rawseti(L, tokenIndex, ++count);
    }

    void pushToken(const Luau::Location& loc, const char* type, const Luau::AstArray<char>& name,
                   std::initializer_list<const char*> modifiers = {}) {
        lua_createtable(L, 0, 5);
        analysis_push_location(L, loc);
        lua_setfield(L, -2, "location");
        lua_pushstring(L, type);
        lua_setfield(L, -2, "type");
        lua_pushlstring(L, name.data, name.size);
        lua_setfield(L, -2, "name");
        if (modifiers.size() > 0) {
            lua_createtable(L, (int)modifiers.size(), 0);
            int i = 1;
            for (const char* modifier : modifiers) {
                lua_pushstring(L, modifier);
                lua_rawseti(L, -2, i++);
            }
            lua_setfield(L, -2, "modifiers");
        }
        lua_rawseti(L, tokenIndex, ++count);
    }

    bool visit(Luau::AstTypeTable* table) override {
        if (table->indexer &&
            table->indexer->indexType->location == table->indexer->resultType->location)
            syntheticTypes.emplace(table->indexer->indexType);
        return true;
    }

    bool visit(Luau::AstTypeUnion* unionType) override {
        for (Luau::AstType* ty : unionType->types) {
            if (auto ref = ty->as<Luau::AstTypeReference>()) {
                if (!ref->prefix && !ref->hasParameterList && ref->name == "nil" &&
                    ref->location.end.column == ref->location.begin.column + 1)
                    syntheticTypes.emplace(ref);
            }
        }
        return true;
    }

    bool visit(Luau::AstTypeReference* ref) override {
        if (syntheticTypes.find(ref) != syntheticTypes.end()) return false;
        if (ref->prefix && ref->prefixLocation)
            pushToken(*ref->prefixLocation, "namespace", ref->prefix->value);
        pushToken(ref->nameLocation, "type", ref->name.value);
        return true;
    }

    bool visit(Luau::AstTypePackGeneric* type) override {
        pushToken(type->location, "namespace", type->genericName.value);
        return true;
    }

    bool visit(Luau::AstStatLocal* stat) override {
        auto scope = Luau::findScopeAtPosition(module, stat->location.begin);
        for (Luau::AstLocal* local : stat->vars) {
            const char* type = "variable";
            if (scope) {
                if (auto ty = scope->lookup(local))
                    type = analysis_semantic_infer_token_type(*ty, "variable");
            }
            pushToken(local->location, type, local->name.value);
        }
        return true;
    }

    bool visit(Luau::AstStatLocalFunction* fn) override {
        pushToken(fn->name->location, "function", fn->name->name.value);
        return true;
    }

    bool visit(Luau::AstExprFunction* fn) override {
        if (fn->self) localMap.insert_or_assign(fn->self, AnalysisSemanticLocalInfo::Self);

        bool first = true;
        for (Luau::AstLocal* local : fn->args) {
            if (first && !fn->self && local->name == "self") {
                pushToken(local->location, "property", local->name.value, { "defaultLibrary" });
                localMap.insert_or_assign(local, AnalysisSemanticLocalInfo::Self);
            } else {
                pushToken(local->location, "parameter", local->name.value);
                localMap.insert_or_assign(local, AnalysisSemanticLocalInfo::Parameter);
            }
            first = false;
        }
        return true;
    }

    bool visit(Luau::AstExprLocal* local) override {
        const char* defaultType = "variable";
        auto localInfo = localMap.find(local->local);
        if (localInfo != localMap.end()) {
            if (localInfo->second == AnalysisSemanticLocalInfo::Self) {
                pushToken(local->location, "property", local->local->name.value,
                          { "defaultLibrary" });
                return true;
            }
            defaultType = "parameter";
        }

        const char* type = defaultType;
        if (auto ty = module.astTypes.find(local))
            type = analysis_semantic_infer_token_type(*ty, defaultType);

        pushToken(local->location, type, local->local->name.value);
        return true;
    }

    bool visit(Luau::AstExprGlobal* global) override {
        auto builtin = builtinGlobals.find(global->name);
        if (builtin != builtinGlobals.end() && std::strlen(global->name.value) > 0) {
            if (global->name == "Enum")
                pushToken(global->location, "enum", global->name.value, { "defaultLibrary" });
            else if (std::isupper(static_cast<unsigned char>(global->name.value[0])))
                pushToken(global->location, "class", global->name.value, { "defaultLibrary" });
            else
                pushToken(global->location,
                          analysis_semantic_infer_token_type(builtin->second, "variable"),
                          global->name.value, { "defaultLibrary", "readonly" });
        } else {
            const char* type = "variable";
            if (auto ty = module.astTypes.find(global))
                type = analysis_semantic_infer_token_type(*ty, "variable");
            pushToken(global->location, type, global->name.value);
        }
        return true;
    }

    bool visit(Luau::AstExprIndexName* index) override {
        auto parentTy = module.astTypes.find(index->expr);
        if (!parentTy) return true;

        bool parentIsBuiltin = false;
        bool parentIsEnum = false;
        if (auto global = index->expr->as<Luau::AstExprGlobal>()) {
            parentIsBuiltin = builtinGlobals.find(global->name) != builtinGlobals.end();
            parentIsEnum = parentIsBuiltin && global->name == "Enum";
        }

        auto propInformation = analysis_lookup_prop(Luau::follow(*parentTy), index->index.value);
        if (propInformation.size() == 1 && propInformation[0].property.readTy) {
            const Luau::Property& prop = propInformation[0].property;
            const char* defaultType = "property";
            if (parentIsEnum)
                defaultType = "enum";
            else if (Luau::hasTag(prop, "EnumItem"))
                defaultType = "enumMember";

            const char* type = analysis_semantic_infer_token_type(*prop.readTy, defaultType);
            if (parentIsBuiltin)
                pushToken(index->indexLocation, type, index->index.value,
                          { "defaultLibrary", "readonly" });
            else if (analysis_semantic_is_metamethod(index->index.value))
                pushToken(index->indexLocation, type, index->index.value, { "defaultLibrary" });
            else
                pushToken(index->indexLocation, type, index->index.value);
        }

        return true;
    }

    bool visit(Luau::AstExprTable* tbl) override {
        for (const Luau::AstExprTable::Item& item : tbl->items) {
            if (item.kind == Luau::AstExprTable::Item::Kind::Record) {
                if (auto ty = module.astTypes.find(item.value)) {
                    const char* type = analysis_semantic_infer_token_type(*ty, "property");
                    if (auto key = item.key->as<Luau::AstExprConstantString>())
                        pushToken(item.key->location, type, key->value);
                    else
                        pushToken(item.key->location, type);
                }
            }
        }
        return true;
    }

    bool visit(Luau::AstStatTypeAlias* alias) override {
        pushToken(alias->nameLocation, "type", alias->name.value);
        return true;
    }

    bool visit(Luau::AstStatBlock* block) override {
        for (Luau::AstStat* stat : block->body) stat->visit(this);
        return false;
    }
};

static int analysis_workspace_semanticTokens(lua_State* L) {
    AnalysisWorkspace* ws = analysis_check_workspace(L, 1);
    std::string moduleName = analysis_workspace_module_name_arg(L, 2);

    Luau::SourceModule* sm = nullptr;
    Luau::ModulePtr m;
    if (!analysis_workspace_check_for_query(L, ws, moduleName, true, true, sm, m)) {
        lua_createtable(L, 0, 0);
        return 1;
    }

    lua_createtable(L, 0, 0);
    int tokenIndex = lua_absindex(L, -1);
    std::unordered_map<Luau::AstName, Luau::TypeId> builtinGlobals;
    analysis_semantic_fill_builtin_globals(builtinGlobals, *sm->names,
                                           ws->frontend->globals.globalScope);
    AnalysisSemanticTokenVisitor visitor{ L, *m, builtinGlobals, tokenIndex };
    sm->root->visit(&visitor);
    return 1;
}

static int analysis_workspace_requireGraph(lua_State* L) {
    AnalysisWorkspace* ws = analysis_check_workspace(L, 1);
    std::optional<std::string> root;
    if (!lua_isnoneornil(L, 2)) root = analysis_workspace_module_name_arg(L, 2);

    std::vector<Luau::ModuleName> modules;
    if (root)
        modules.push_back(*root);
    else {
        for (const auto& [moduleName, _] : ws->frontend->sourceNodes) modules.push_back(moduleName);
        for (const std::string& moduleName : ws->seenModules) modules.push_back(moduleName);
    }
    std::sort(modules.begin(), modules.end());
    modules.erase(std::unique(modules.begin(), modules.end()), modules.end());

    lua_createtable(L, 0, 2);
    lua_createtable(L, (int)modules.size(), 0);
    for (size_t i = 0; i < modules.size(); ++i) {
        lua_pushlstring(L, modules[i].data(), modules[i].size());
        lua_rawseti(L, -2, (int)(i + 1));
    }
    lua_setfield(L, -2, "nodes");

    lua_createtable(L, 0, 0);
    int edgeIndex = 1;
    for (const Luau::ModuleName& from : modules) {
        auto it = ws->frontend->sourceNodes.find(from);
        if (it == ws->frontend->sourceNodes.end() || !it->second) continue;
        for (const Luau::ModuleName& to : it->second->requireSet) {
            lua_createtable(L, 0, 2);
            lua_pushlstring(L, from.data(), from.size());
            lua_setfield(L, -2, "from");
            lua_pushlstring(L, to.data(), to.size());
            lua_setfield(L, -2, "to");
            lua_rawseti(L, -2, edgeIndex++);
        }
    }
    lua_setfield(L, -2, "edges");
    return 1;
}

static const char* analysis_comment_type_to_string(Luau::Lexeme::Type type) {
    switch (type) {
        case Luau::Lexeme::Comment:
            return "line";
        case Luau::Lexeme::BlockComment:
            return "block";
        case Luau::Lexeme::BrokenComment:
            return "broken";
        default:
            return "unknown";
    }
}

static int analysis_workspace_comments(lua_State* L) {
    AnalysisWorkspace* ws = analysis_check_workspace(L, 1);
    std::string moduleName = analysis_workspace_module_name_arg(L, 2);

    try {
        ws->frontend->parse(moduleName);
        ws->seenModules.insert(moduleName);
    } catch (...) {
        lua_createtable(L, 0, 2);
        lua_createtable(L, 0, 0);
        lua_setfield(L, -2, "comments");
        lua_createtable(L, 0, 0);
        lua_setfield(L, -2, "hotcomments");
        return 1;
    }

    Luau::SourceModule* sm = ws->frontend->getSourceModule(moduleName);
    lua_createtable(L, 0, 2);
    lua_createtable(L, sm ? (int)sm->commentLocations.size() : 0, 0);
    if (sm) {
        for (size_t i = 0; i < sm->commentLocations.size(); ++i) {
            lua_createtable(L, 0, 2);
            lua_pushstring(L, analysis_comment_type_to_string(sm->commentLocations[i].type));
            lua_setfield(L, -2, "type");
            analysis_push_location(L, sm->commentLocations[i].location);
            lua_setfield(L, -2, "location");
            lua_rawseti(L, -2, (int)(i + 1));
        }
    }
    lua_setfield(L, -2, "comments");

    lua_createtable(L, sm ? (int)sm->hotcomments.size() : 0, 0);
    if (sm) {
        for (size_t i = 0; i < sm->hotcomments.size(); ++i) {
            lua_createtable(L, 0, 3);
            lua_pushboolean(L, sm->hotcomments[i].header);
            lua_setfield(L, -2, "header");
            lua_pushlstring(L, sm->hotcomments[i].content.data(),
                            sm->hotcomments[i].content.size());
            lua_setfield(L, -2, "content");
            analysis_push_location(L, sm->hotcomments[i].location);
            lua_setfield(L, -2, "location");
            lua_rawseti(L, -2, (int)(i + 1));
        }
    }
    lua_setfield(L, -2, "hotcomments");
    return 1;
}

static luaL_Reg analysisWorkspaceMethods[] = {
    { "checkFile", analysis_workspace_checkFile },
    { "typeAt", analysis_workspace_typeAt },
    { "typeofModule", analysis_workspace_typeofModule },
    { "autocomplete", analysis_workspace_autocomplete },
    { "completionInfo", analysis_workspace_completionInfo },
    { "hoverInfo", analysis_workspace_hoverInfo },
    { "symbolAt", analysis_workspace_symbolAt },
    { "definitionAt", analysis_workspace_definitionAt },
    { "typeDefinitionAt", analysis_workspace_typeDefinitionAt },
    { "resolveRequireAt", analysis_workspace_resolveRequireAt },
    { "referencesAt", analysis_workspace_referencesAt },
    { "renameInfo", analysis_workspace_renameInfo },
    { "signatureHelp", analysis_workspace_signatureHelp },
    { "inlayHints", analysis_workspace_inlayHints },
    { "inlayHintFacts", analysis_workspace_inlayHintFacts },
    { "semanticTokens", analysis_workspace_semanticTokens },
    { "requireGraph", analysis_workspace_requireGraph },
    { "comments", analysis_workspace_comments },
    { "moduleName", analysis_workspace_moduleName },
    { "modulePath", analysis_workspace_modulePath },
    { "setSource", analysis_workspace_setSource },
    { "clearSource", analysis_workspace_clearSource },
    { "parseFile", analysis_workspace_parseFile },
    { "parseFiles", analysis_workspace_parseFiles },
    { "moduleInfo", analysis_workspace_moduleInfo },
    { "knownModules", analysis_workspace_knownModules },
    { "dependencies", analysis_workspace_dependencies },
    { "dependents", analysis_workspace_dependents },
    { "stats", analysis_workspace_stats },
    { "clearStats", analysis_workspace_clearStats },
    { "markDirty", analysis_workspace_markDirty },
    { "markAllDirty", analysis_workspace_markAllDirty },
    { "clearConfigCache", analysis_workspace_clearConfigCache },
    { "reconfigure", analysis_workspace_reconfigure },
    { "loadDefinitions", analysis_workspace_loadDefinitions },
    { "replaceDefinitions", analysis_workspace_replaceDefinitions },
    { "definitionPackages", analysis_workspace_definitionPackages },
    { "cancelActive", analysis_workspace_cancelActive },
    { nullptr, nullptr },
};

static udataDef analysisWorkspaceDef = {
    .name = "AnalysisWorkspace",
    .size = sizeof(AnalysisWorkspace),
    .fields = nullptr,
    .indexFallback = nullptr,
    .newindexFallback = nullptr,
    .metamethods = nullptr,
    .dotcallMethods = nullptr,
    .namecallMethods = nullptr,
    .bothcallMethods = analysisWorkspaceMethods,
    .destructor = analysis_workspace_dtor,
};

static udataRef* analysis_workspace_ref(lua_State* L) {
    if (udataRef* ref = eryxUdata_getudata(L, analysisWorkspaceDef.name)) {
        return ref;
    }

    return eryxUdata_registerudata(L, &analysisWorkspaceDef);
}

ERYX_API void eryx_luau_register_analysis_types(lua_State* L) { analysis_workspace_ref(L); }

ERYX_API int eryx_luau_createWorkspace(lua_State* L) {
    Luau::Mode mode = parse_mode_opt(L, 1, Luau::Mode::Strict);
    std::optional<Luau::SolverMode> solverMode = parse_solver_opt(L, 1);
    if (!solverMode) solverMode = Luau::SolverMode::New;
    bool retainFullTypeGraphs = false;
    if (lua_istable(L, 1)) {
        lua_getfield(L, 1, "retainFullTypeGraphs");
        if (lua_isboolean(L, -1)) retainFullTypeGraphs = lua_toboolean(L, -1) != 0;
        lua_pop(L, 1);
    }

    if (solverMode && *solverMode == Luau::SolverMode::New) analysis_apply_new_solver_flags();

    auto* ws = new (eryxUdata_pushudata(L, analysis_workspace_ref(L))) AnalysisWorkspace;
    ws->mode = mode;
    ws->solverMode = solverMode;
    ws->checkOptions.retainFullTypeGraphs = retainFullTypeGraphs;
    ws->checkOptions.runLintChecks = true;
    ws->fileResolver.mainModule = "=workspace";
    ws->configResolver.L = L;
    ws->configResolver.defaultMode = mode;

    if (solverMode) {
        ws->frontend =
            std::make_unique<Luau::Frontend>(*solverMode, (Luau::FileResolver*)&ws->fileResolver,
                                             &ws->configResolver, ws->checkOptions);
    } else {
        ws->frontend = std::make_unique<Luau::Frontend>((Luau::FileResolver*)&ws->fileResolver,
                                                        &ws->configResolver, ws->checkOptions);
    }

    Luau::registerBuiltinGlobals(*ws->frontend, ws->frontend->globals);
    Luau::freeze(ws->frontend->globals.globalTypes);
    collect_definitions_opt(L, 1, ws->definitions);
    for (const auto& [name, source] : ws->definitions) {
        AnalysisLoadedDefinition state;
        load_workspace_definition(*ws->frontend, source, name, &state);
        ws->loadedDefinitions.push_back(std::move(state));
    }

    return 1;
}
// static Luau::Frontend typecheck(const char* source, const char* fileName, bool annotate) {
//     return frontend;
// }

// ---------------------------------------------------------------------------
// eryx_luau_check(L)   –   lua_CFunction
//
// Args:  (source: string [, options: {mode?, annotate?}])
// Returns: { errors: {...}, annotated?: string }
// ---------------------------------------------------------------------------
ERYX_API int eryx_luau_check(lua_State* L) {
    size_t srcLen = 0;
    const char* src = luaL_checklstring(L, 1, &srcLen);

    Luau::Mode mode = Luau::Mode::Nonstrict;
    bool annotate = false;
    bool accumulateNested = true;

    const char* filePath = nullptr;
    size_t filePathLen = 0;
    std::optional<Luau::SolverMode> solverMode = std::nullopt;

    if (lua_istable(L, 2)) {
        mode = parse_mode_opt(L, 2, mode);
        solverMode = parse_solver_opt(L, 2);
        lua_getfield(L, 2, "annotate");
        if (lua_isboolean(L, -1)) annotate = lua_toboolean(L, -1) != 0;
        lua_pop(L, 1);
        accumulateNested = parse_accumulate_nested_opt(L, 2, accumulateNested);
        read_file_path_opt(L, 2, filePath, filePathLen);
    }

    std::string canonicalMainModule;
    if (filePath)
        canonicalMainModule = analysis_canonical_file_path(std::string_view(filePath, filePathLen));
    const char* mainModule = filePath ? canonicalMainModule.c_str() : "=main";

    if (solverMode && *solverMode == Luau::SolverMode::New) analysis_apply_new_solver_flags();

    AnalysisCancellationScope cancellation;

    // Configure type checker
    Luau::FrontendOptions frontendOptions;
    frontendOptions.retainFullTypeGraphs = annotate;
    frontendOptions.runLintChecks = true;
    cancellation.apply(frontendOptions);

    EryxFileResolver fileResolver;
    fileResolver.mainSource = src;
    fileResolver.mainModule = mainModule;
    EryxConfigResolver configResolver;
    configResolver.L = L;
    configResolver.defaultMode = mode;

    // TODO: Why do we need that cast?
    std::unique_ptr<Luau::Frontend> frontendPtr;
    if (solverMode)
        frontendPtr = std::make_unique<Luau::Frontend>(
            *solverMode, (Luau::FileResolver*)&fileResolver, &configResolver, frontendOptions);
    else
        frontendPtr = std::make_unique<Luau::Frontend>((Luau::FileResolver*)&fileResolver,
                                                       &configResolver, frontendOptions);
    Luau::Frontend& frontend = *frontendPtr;

    Luau::registerBuiltinGlobals(frontend, frontend.globals);
    Luau::freeze(frontend.globals.globalTypes);

    // Load optional definition files
    load_definitions_opt(L, 2, frontend);

    // Run a type check
    Luau::CheckResult cr;
    std::string crashMessage;
    bool checkOk = analysis_safe_check(frontend, mainModule, frontendOptions, accumulateNested, cr,
                                       crashMessage);
    analysis_throw_if_cancelled(L, cancellation);
    analysis_push_check_result(L, frontend, mainModule, cr, checkOk, crashMessage, annotate);
    return 1;
}

// ---------------------------------------------------------------------------
// eryx_luau_typeAt(L)   –   lua_CFunction
//
// Args:  (source: string, line: number, column: number [, options: {mode?}])
// Returns: string?
// ---------------------------------------------------------------------------
ERYX_API int eryx_luau_typeAt(lua_State* L) {
    size_t srcLen = 0;
    const char* src = luaL_checklstring(L, 1, &srcLen);
    int line = (int)luaL_checkinteger(L, 2);
    int col = (int)luaL_checkinteger(L, 3);

    Luau::Mode mode = parse_mode_opt(L, 4, Luau::Mode::Strict);
    bool detailed = false;
    std::optional<Luau::SolverMode> solverMode = std::nullopt;
    if (lua_istable(L, 4)) {
        solverMode = parse_solver_opt(L, 4);
        lua_getfield(L, 4, "detailed");
        if (lua_isboolean(L, -1)) detailed = lua_toboolean(L, -1) != 0;
        lua_pop(L, 1);
    }
    const char* filePath = nullptr;
    size_t filePathLen = 0;
    read_file_path_opt(L, 4, filePath, filePathLen);

    Luau::Position pos{ (unsigned)(line - 1), (unsigned)(col - 1) };

    std::string canonicalMainModule;
    if (filePath)
        canonicalMainModule = analysis_canonical_file_path(std::string_view(filePath, filePathLen));
    const char* mainModule = filePath ? canonicalMainModule.c_str() : "=main";

    if (solverMode && *solverMode == Luau::SolverMode::New) analysis_apply_new_solver_flags();

    AnalysisCancellationScope cancellation;

    // Configure type checker
    Luau::FrontendOptions frontendOptions;
    frontendOptions.retainFullTypeGraphs = true;
    frontendOptions.runLintChecks = true;
    cancellation.apply(frontendOptions);

    EryxFileResolver fileResolver;
    fileResolver.mainSource = src;
    fileResolver.mainModule = mainModule;
    EryxConfigResolver configResolver;
    configResolver.L = L;
    configResolver.defaultMode = mode;

    // TODO: Why do we need that cast?
    std::unique_ptr<Luau::Frontend> frontendPtr;
    if (solverMode)
        frontendPtr = std::make_unique<Luau::Frontend>(
            *solverMode, (Luau::FileResolver*)&fileResolver, &configResolver, frontendOptions);
    else
        frontendPtr = std::make_unique<Luau::Frontend>((Luau::FileResolver*)&fileResolver,
                                                       &configResolver, frontendOptions);
    Luau::Frontend& frontend = *frontendPtr;

    Luau::registerBuiltinGlobals(frontend, frontend.globals);
    Luau::freeze(frontend.globals.globalTypes);

    load_definitions_opt(L, 4, frontend);
    std::string typeAtCrash;
    if (!analysis_safe_check(frontend, mainModule, frontendOptions, typeAtCrash)) {
        analysis_throw_if_cancelled(L, cancellation);
        lua_pushnil(L);
        return 1;
    }
    analysis_throw_if_cancelled(L, cancellation);

    Luau::SourceModule* sm = frontend.getSourceModule(mainModule);
    Luau::ModulePtr m = frontend.moduleResolver.getModule(mainModule);

    if (!sm || !m) {
        lua_pushnil(L);
        return 1;
    }

    if (analysis_push_type_at_from_checked_module(L, *m, *sm, pos, detailed)) return 1;

    lua_pushnil(L);
    return 1;
}

// ---------------------------------------------------------------------------
// eryx_luau_autocomplete(L)   –   lua_CFunction
//
// Args:  (source: string, line: number, column: number [, options: {mode?}])
// Returns: { context: string, entries: { [name]: {...} } }
// ---------------------------------------------------------------------------
ERYX_API int eryx_luau_autocomplete(lua_State* L) {
    size_t srcLen = 0;
    const char* src = luaL_checklstring(L, 1, &srcLen);
    int line = (int)luaL_checkinteger(L, 2);
    int col = (int)luaL_checkinteger(L, 3);

    Luau::Mode mode = parse_mode_opt(L, 4, Luau::Mode::Strict);
    bool detailed = false;
    std::optional<Luau::SolverMode> solverMode = std::nullopt;
    if (lua_istable(L, 4)) {
        solverMode = parse_solver_opt(L, 4);
        lua_getfield(L, 4, "detailed");
        if (lua_isboolean(L, -1)) detailed = lua_toboolean(L, -1) != 0;
        lua_pop(L, 1);
    }
    const char* filePath = nullptr;
    size_t filePathLen = 0;
    read_file_path_opt(L, 4, filePath, filePathLen);

    Luau::Position pos{ (unsigned)(line - 1), (unsigned)(col - 1) };

    std::string canonicalMainModule;
    if (filePath)
        canonicalMainModule = analysis_canonical_file_path(std::string_view(filePath, filePathLen));
    const char* mainModule = filePath ? canonicalMainModule.c_str() : "=main";

    if (solverMode && *solverMode == Luau::SolverMode::New) analysis_apply_new_solver_flags();

    AnalysisCancellationScope cancellation;

    // Configure type checker
    Luau::FrontendOptions frontendOptions;
    frontendOptions.retainFullTypeGraphs = true;
    frontendOptions.runLintChecks = true;
    cancellation.apply(frontendOptions);

    EryxFileResolver fileResolver;
    fileResolver.mainSource = src;
    fileResolver.mainModule = mainModule;
    EryxConfigResolver configResolver;
    configResolver.L = L;
    configResolver.defaultMode = mode;

    // TODO: Why do we need that cast?
    std::unique_ptr<Luau::Frontend> frontendPtr;
    if (solverMode)
        frontendPtr = std::make_unique<Luau::Frontend>(
            *solverMode, (Luau::FileResolver*)&fileResolver, &configResolver, frontendOptions);
    else
        frontendPtr = std::make_unique<Luau::Frontend>((Luau::FileResolver*)&fileResolver,
                                                       &configResolver, frontendOptions);
    Luau::Frontend& frontend = *frontendPtr;

    Luau::registerBuiltinGlobals(frontend, frontend.globals);
    Luau::freeze(frontend.globals.globalTypes);
    Luau::freeze(frontend.globalsForAutocomplete.globalTypes);

    // Run autocomplete type check
    load_definitions_opt(L, 4, frontend);
    Luau::FrontendOptions acOpts = frontendOptions;
    acOpts.forAutocomplete = true;
    std::string acCrash;
    if (!analysis_safe_check(frontend, mainModule, acOpts, acCrash)) {
        analysis_throw_if_cancelled(L, cancellation);
        lua_createtable(L, 0, 2);
        lua_pushstring(L, "Unknown");
        lua_setfield(L, -2, "context");
        lua_createtable(L, 0, 0);
        lua_setfield(L, -2, "entries");
        return 1;
    }
    analysis_throw_if_cancelled(L, cancellation);

    Luau::AutocompleteResult acResult = Luau::autocomplete(frontend, mainModule, pos, nullptr);
    analysis_push_autocomplete_result(L, acResult, detailed);
    return 1;
}

// ---------------------------------------------------------------------------
// eryx_luau_typeofModule(L)   –   lua_CFunction
//
// Args:  (source: string [, options: {mode?, detailed?, filePath?}])
// Returns: string? | { display: string, source: "Module", typePack: table, moduleName?: string }
// ---------------------------------------------------------------------------
ERYX_API int eryx_luau_typeofModule(lua_State* L) {
    size_t srcLen = 0;
    const char* src = luaL_checklstring(L, 1, &srcLen);

    Luau::Mode mode = parse_mode_opt(L, 2, Luau::Mode::Strict);
    bool detailed = false;
    std::optional<Luau::SolverMode> solverMode = std::nullopt;
    if (lua_istable(L, 2)) {
        solverMode = parse_solver_opt(L, 2);
        lua_getfield(L, 2, "detailed");
        if (lua_isboolean(L, -1)) detailed = lua_toboolean(L, -1) != 0;
        lua_pop(L, 1);
    }
    const char* filePath = nullptr;
    size_t filePathLen = 0;
    read_file_path_opt(L, 2, filePath, filePathLen);

    std::string canonicalMainModule;
    if (filePath)
        canonicalMainModule = analysis_canonical_file_path(std::string_view(filePath, filePathLen));
    const char* mainModule = filePath ? canonicalMainModule.c_str() : "=main";

    if (solverMode && *solverMode == Luau::SolverMode::New) analysis_apply_new_solver_flags();

    AnalysisCancellationScope cancellation;

    Luau::FrontendOptions frontendOptions;
    frontendOptions.retainFullTypeGraphs = detailed;
    frontendOptions.runLintChecks = true;
    cancellation.apply(frontendOptions);

    EryxFileResolver fileResolver;
    fileResolver.mainSource = src;
    fileResolver.mainModule = mainModule;
    EryxConfigResolver configResolver;
    configResolver.L = L;
    configResolver.defaultMode = mode;

    std::unique_ptr<Luau::Frontend> frontendPtr;
    if (solverMode)
        frontendPtr = std::make_unique<Luau::Frontend>(
            *solverMode, (Luau::FileResolver*)&fileResolver, &configResolver, frontendOptions);
    else
        frontendPtr = std::make_unique<Luau::Frontend>((Luau::FileResolver*)&fileResolver,
                                                       &configResolver, frontendOptions);
    Luau::Frontend& frontend = *frontendPtr;

    Luau::registerBuiltinGlobals(frontend, frontend.globals);
    Luau::freeze(frontend.globals.globalTypes);

    load_definitions_opt(L, 2, frontend);
    std::string crashMessage;
    if (!analysis_safe_check(frontend, mainModule, frontendOptions, crashMessage)) {
        analysis_throw_if_cancelled(L, cancellation);
        lua_pushnil(L);
        return 1;
    }
    analysis_throw_if_cancelled(L, cancellation);

    Luau::ModulePtr m = frontend.moduleResolver.getModule(mainModule);
    if (!analysis_push_typeof_module_result(L, frontend, m, detailed)) {
        lua_pushnil(L);
    }

    return 1;
}

static int lua_collectgarbage(lua_State* L) {
    const char* option = luaL_optstring(L, 1, "collect");

    if (strcmp(option, "collect") == 0) {
        lua_gc(L, LUA_GCCOLLECT, 0);
        return 0;
    }

    if (strcmp(option, "count") == 0) {
        int c = lua_gc(L, LUA_GCCOUNT, 0);
        lua_pushnumber(L, c);
        return 1;
    }

    luaL_error(L, "collectgarbage must be called with 'count' or 'collect'");
}

ERYX_API lua_State* eryx_initialise_environment(const char* sourceFilename) {
    eryx_enable_all_luau_flags();

    // Create Lua state
    lua_State* L = luaL_newstate();
    if (!L) {
        std::cerr << "Failed to create Lua state" << std::endl;
        return NULL;
    }

    // lua_gc(L, LUA_GCSETGOAL, 100);

    // Register the handler for an Exception being raised in a pcall
    lua_callbacks(L)->debugprotectederror = [](lua_State* L) {
        void* p = lua_touserdata(L, -1);
        if (!p || ((LuaException*)p)->tag != LUA_EXCEPTION_TAG) return;
        auto* ex = (LuaException*)p;
        if (!ex->traceback.empty()) return;  // already populated

        eryx_exception_populate_tb(L, ex, 1);
    };

    // Enable Native CodeGen
    if (lua_codegen_isSupported()) {
        lua_codegen_create(L);
    } else {
        std::cerr << "Warning: Luau Native CodeGen not supported on this platform." << std::endl;
    }

    // Open standard libraries
    luaL_openlibs(L);

    static const luaL_Reg funcs[] = {
        // { "loadstring", lua_loadstring },
        { "collectgarbage", lua_collectgarbage },
        // { "callgrind", lua_callgrind },
        { NULL, NULL },
    };

    lua_pushvalue(L, LUA_GLOBALSINDEX);
    luaL_register(L, NULL, funcs);
    lua_pop(L, 1);

    // Install Ctrl+C handler + Luau VM interrupt so scripts can be stopped
    // SetConsoleCtrlHandler(main_ctrl_handler, TRUE);
    // lua_callbacks(L)->interrupt = [](lua_State* L, int /*gc*/) {
    //     if (g_main_interrupted) {
    //         g_main_interrupted = false;
    //         eryx_exception_push_keyboard_interrupt(L);
    //         lua_error(L);
    //     }
    // };

    // Exceptions are going to overwrite pcall and xpcall
    exception_lib_register(L);
    unicode_string_lib_register(L);
    eryxUdata_initialiseEnvironment(L);

    // Register our custom print
    lua_pushcfunction(L, eryx_lua_print, "print");
    lua_setglobal(L, "print");

    lua_pushcclosurek(
        L,
        [](lua_State* L) -> int {
            lua_pushboolean(L, luaG_isnative(L, 1));
            return 1;
        },
        "is_native", 0, nullptr);
    lua_setglobal(L, "is_native");

    // Provide our custom require function
    lua_pushcfunction(L, eryx_lua_require, "require");
    lua_setglobal(L, "require");

    // Set _DIR and _FILE
    if (sourceFilename) {
        std::filesystem::path scriptPath = std::filesystem::absolute(sourceFilename);
        std::string scriptDir = scriptPath.parent_path().string();
        std::string scriptFile = scriptPath.string();

        lua_pushstring(L, scriptDir.c_str());
        lua_setglobal(L, "_DIR");

        lua_pushstring(L, scriptFile.c_str());
        lua_setglobal(L, "_FILE");
    }

    // Set _VERSION. This is the Eryx runtime version (e.g. "0.1.0", or
    // "0.1.0+5.g736ffca" for a build past the tag), not the Luau version.
    std::string version = ERYX_VERSION_DISPLAY;
    lua_pushstring(L, ("eryx " + version).c_str());
    lua_setglobal(L, "_VERSION");

    // Build _RUNTIME table
    lua_newtable(L);
    lua_pushstring(L, "eryx");
    lua_setfield(L, -2, "name");
    lua_pushstring(L, "https://eryx.bsnk.me");
    lua_setfield(L, -2, "url");
    lua_newtable(L);  // version
    lua_pushstring(L, version.c_str());
    lua_setfield(L, -2, "display");
    lua_newtable(L);  // semantic
    lua_pushnumber(L, ERYX_VERSION_MAJOR);
    lua_setfield(L, -2, "major");
    lua_pushnumber(L, ERYX_VERSION_MINOR);
    lua_setfield(L, -2, "minor");
    lua_pushnumber(L, ERYX_VERSION_PATCH);
    lua_setfield(L, -2, "patch");
    // prerelease is always omitted for now (spec: type it as nil).
    lua_pushnil(L);
    lua_setfield(L, -2, "prerelease");
    // build metadata: empty on an exact release, "<distance>.g<hash>" otherwise.
    if (ERYX_VERSION_BUILD[0] != '\0') {
        lua_pushstring(L, ERYX_VERSION_BUILD);
    } else {
        lua_pushnil(L);
    }
    lua_setfield(L, -2, "build");
    lua_setreadonly(L, -1, true);
    lua_setfield(L, -2, "semantic");
    lua_newtable(L);  // git
    lua_pushstring(L, "https://github.com/Bottersnike/eryx");
    lua_setfield(L, -2, "url");
    lua_pushstring(L, ERYX_GIT_HASH);
    lua_setfield(L, -2, "commit");
    lua_pushstring(L, ERYX_GIT_BRANCH);
    lua_setfield(L, -2, "branch");
    lua_setreadonly(L, -1, true);
    lua_setfield(L, -2, "git");
    lua_setreadonly(L, -1, true);
    lua_setfield(L, -2, "version");
    lua_setreadonly(L, -1, true);
    lua_setglobal(L, "_RUNTIME");

    // Build _LUAU table
    lua_newtable(L);
    lua_pushstring(L, "https://github.com/luau-lang/luau");
    lua_setfield(L, -2, "url");
    lua_newtable(L);  // version
    lua_pushstring(L, LUAU_APPROX_VERSION);
    lua_setfield(L, -2, "display");
    lua_pushnumber(L, LUAU_VERSION_MAJOR);
    lua_setfield(L, -2, "major");
    lua_pushnumber(L, LUAU_VERSION_MINOR);
    lua_setfield(L, -2, "minor");
    lua_setreadonly(L, -1, true);
    lua_setfield(L, -2, "version");
    lua_setreadonly(L, -1, true);
    lua_setglobal(L, "_LUAU");

    // Sandbox all libraries
    // ! REQUIRED FOR NATIVE CODE GEN
    luaL_sandbox(L);

    return L;
}

ERYX_API void eryx_destroy_environment(lua_State* L) {
    if (!L) {
        return;
    }

    exception_lib_unregister(L);
    eryxUdata_destroyEnvironment(L);
    lua_close(L);
}
