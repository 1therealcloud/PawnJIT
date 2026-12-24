/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 *
 * The original code is copyright (c) 2026, 1therealcloud.
 */

#include "vm.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <thread>

#if defined(_WIN32)
#   include <windows.h>
#endif

volatile uint32_t g_currentSeed = 0;

const char* const kFuzzNativeNames[NATIVE_COUNT] = {"trace", "setref", "mutate", "reenter", "fail", "sleep", "allot"};

namespace
{
    constexpr int kMaxResumes = 64;

    Engine g_engine = Engine::Interpreter;
    Result* g_result = nullptr;
    int g_depth = 0;

    std::atomic<uint32_t> g_heartbeat{0};

    int Exec(AMX* amx, cell* retval, int index)
    {
        if (g_engine == Engine::Jit)
        {
            int error = AMX_ERR_NONE;
            if (PreparePawnJITThreadFaultContainment() && g_pawnJITRuntime.Execute(amx, retval, index, error, &amx_Exec))
            {
                ++g_result->jitRuns;
                return error;
            }
            ++g_result->vmFallbacks;
        }
        return amx_Exec(amx, retval, index);
    }

    unsigned char* Data(AMX* amx)
    {
        return amx->data != nullptr ? amx->data : amx->base + reinterpret_cast<AMX_HEADER*>(amx->base)->dat;
    }

    /* data, live heap and live stack; what lies between them is garbage */
    template <typename Visitor>
    void VisitLiveCells(AMX* amx, Visitor visit)
    {
        const auto* data = reinterpret_cast<const cell*>(Data(amx));
        for (cell address = 0; address < amx->hea; address += sizeof(cell))
            visit(data[address / sizeof(cell)]);
        for (cell address = amx->stk; address <= amx->stp; address += sizeof(cell))
            visit(data[address / sizeof(cell)]);
    }

    void Record(AMX* amx, cell native)
    {
        uint32_t hash = 2166136261u;
        VisitLiveCells(amx, [&hash](cell value) { hash = (hash ^ static_cast<uint32_t>(value)) * 16777619u; hash ^= hash >> 15; });
        g_result->events.push_back({native, amx->cip, amx->frm, amx->stk, amx->hea, hash});
        ++g_heartbeat;
    }

    int ExecRecorded(AMX* amx, cell* retval, int index)
    {
        cell value = 0x7E57;
        ++g_depth;
        const int error = Exec(amx, &value, index);
        --g_depth;
        char line[256];
        std::snprintf(line, sizeof(line), "exec %d: error %d ret %d | pri %d alt %d cip %d frm %d stk %d hea %d rstk %d rhea %d", index, error, value, amx->pri, amx->alt,
            amx->cip, amx->frm, amx->stk, amx->hea, amx->reset_stk, amx->reset_hea);
        g_result->calls.push_back(line);
        if (retval != nullptr)
            *retval = value;
        return error;
    }

    /* fuzz natives */

    cell AMX_NATIVE_CALL n_trace(AMX* amx, const cell* params)
    {
        Record(amx, NATIVE_TRACE);
        uint32_t hash = 17;
        for (cell i = 1; i <= params[0] / static_cast<cell>(sizeof(cell)); ++i)
            hash = hash * 31 + static_cast<uint32_t>(params[i]);
        return static_cast<cell>(hash);
    }

    cell AMX_NATIVE_CALL n_setref(AMX* amx, const cell* params)
    {
        Record(amx, NATIVE_SET_REF);
        cell* address = nullptr;
        if (amx_GetAddr(amx, params[1], &address) != AMX_ERR_NONE)
            return -1;
        const cell old = *address;
        *address = old * 7 + 3;
        return old;
    }

    cell AMX_NATIVE_CALL n_mutate(AMX* amx, const cell* params)
    {
        Record(amx, NATIVE_MUTATE);
        auto* data = reinterpret_cast<cell*>(Data(amx));
        data[static_cast<uint32_t>(params[1]) % 16] += 5;
        return 0;
    }

    cell AMX_NATIVE_CALL n_reenter(AMX* amx, const cell* params)
    {
        Record(amx, NATIVE_REENTER);
        if (g_depth >= 3)
            return -1;
        /* the last public takes two values and a reference to the first scalar */
        int count = 0;
        amx_NumPublics(amx, &count);
        cell value = 0;
        amx_Push(amx, 0);
        amx_Push(amx, params[2]);
        amx_Push(amx, params[1]);
        const int error = ExecRecorded(amx, &value, count - 1);
        return error == AMX_ERR_NONE ? value : -error;
    }

    cell AMX_NATIVE_CALL n_fail(AMX* amx, const cell* params)
    {
        Record(amx, NATIVE_FAIL);
        if ((params[1] & 7) == 0)
            amx_RaiseError(amx, AMX_ERR_NATIVE);
        return params[1];
    }

    cell AMX_NATIVE_CALL n_sleep(AMX* amx, const cell* params)
    {
        Record(amx, NATIVE_SLEEP);
        /* a nested call cannot be resumed */
        if (g_depth == 1)
            amx_RaiseError(amx, AMX_ERR_SLEEP);
        return params[1] + 1;
    }

    cell AMX_NATIVE_CALL n_allot(AMX* amx, const cell* params)
    {
        Record(amx, NATIVE_ALLOT);
        cell address = 0;
        cell* physical = nullptr;
        if (amx_Allot(amx, 4, &address, &physical) != AMX_ERR_NONE)
            return -1;
        for (int i = 0; i < 4; ++i)
            physical[i] = params[1] + i;
        amx_Release(amx, address);
        return address;
    }

    const AMX_NATIVE_INFO kFuzzNatives[] = {
        {kFuzzNativeNames[NATIVE_TRACE], n_trace}, {kFuzzNativeNames[NATIVE_SET_REF], n_setref}, {kFuzzNativeNames[NATIVE_MUTATE], n_mutate},
        {kFuzzNativeNames[NATIVE_REENTER], n_reenter}, {kFuzzNativeNames[NATIVE_FAIL], n_fail}, {kFuzzNativeNames[NATIVE_SLEEP], n_sleep},
        {kFuzzNativeNames[NATIVE_ALLOT], n_allot}, {nullptr, nullptr}};

    /* the few open.mp natives jit_all.pwn needs, without anything that depends on time */

    std::string GetString(AMX* amx, cell address)
    {
        cell* physical = nullptr;
        int length = 0;
        if (amx_GetAddr(amx, address, &physical) != AMX_ERR_NONE || amx_StrLen(physical, &length) != AMX_ERR_NONE)
            return {};
        std::string text(static_cast<std::size_t>(length) + 1, '\0');
        amx_GetString(&text[0], physical, 0, text.size());
        text.resize(static_cast<std::size_t>(length));
        return text;
    }

    std::string Format(AMX* amx, const cell* params, int formatIndex)
    {
        const std::string format = GetString(amx, params[formatIndex]);
        const int count = params[0] / static_cast<cell>(sizeof(cell));
        int next = formatIndex + 1;
        std::string text;
        for (std::size_t i = 0; i < format.size(); ++i)
        {
            if (format[i] != '%')
            {
                text += format[i];
                continue;
            }
            std::string spec = "%";
            while (++i < format.size() && std::strchr("-+ 0123456789.", format[i]) != nullptr)
                spec += format[i];
            if (i >= format.size())
                break;
            if (format[i] == '%')
            {
                text += '%';
                continue;
            }
            cell* argument = nullptr;
            if (next > count || amx_GetAddr(amx, params[next], &argument) != AMX_ERR_NONE)
                break;
            char buffer[128];
            float number = 0.0f;
            switch (format[i])
            {
                case 's':
                    text += GetString(amx, params[next]);
                    break;
                case 'f':
                    std::memcpy(&number, argument, sizeof(number));
                    std::snprintf(buffer, sizeof(buffer), (spec + 'f').c_str(), number);
                    text += buffer;
                    break;
                default:
                    std::snprintf(buffer, sizeof(buffer), (spec + (format[i] == 'i' ? 'd' : format[i])).c_str(), *argument);
                    text += buffer;
                    break;
            }
            ++next;
        }
        return text;
    }

    cell AMX_NATIVE_CALL s_printf(AMX* amx, const cell* params)
    {
        g_result->output.push_back(Format(amx, params, 1));
        ++g_heartbeat;
        return 1;
    }

    cell AMX_NATIVE_CALL s_format(AMX* amx, const cell* params)
    {
        cell* destination = nullptr;
        amx_GetAddr(amx, params[1], &destination);
        const std::string text = Format(amx, params, 3);
        amx_SetString(destination, text.c_str(), 0, 0, static_cast<std::size_t>(params[2]));
        return static_cast<cell>(text.size());
    }

    cell AMX_NATIVE_CALL s_zero(AMX*, const cell*)
    {
        return 0;
    }

    cell AMX_NATIVE_CALL s_maxplayers(AMX*, const cell*)
    {
        return 1000;
    }

    cell AMX_NATIVE_CALL s_calllocal(AMX* amx, const cell* params)
    {
        int index = 0;
        if (amx_FindPublic(amx, GetString(amx, params[1]).c_str(), &index) != AMX_ERR_NONE)
            return 0;
        /* integers only, which is all the test uses */
        for (int i = params[0] / static_cast<cell>(sizeof(cell)); i > 2; --i)
        {
            cell* argument = nullptr;
            amx_GetAddr(amx, params[i], &argument);
            amx_Push(amx, *argument);
        }
        cell value = 0;
        Exec(amx, &value, index);
        return value;
    }

    cell AMX_NATIVE_CALL s_strlen(AMX* amx, const cell* params)
    {
        return static_cast<cell>(GetString(amx, params[1]).size());
    }

    cell AMX_NATIVE_CALL s_strcmp(AMX* amx, const cell* params)
    {
        const int order = GetString(amx, params[1]).compare(GetString(amx, params[2]));
        return order < 0 ? -1 : order > 0;
    }

    cell AMX_NATIVE_CALL s_strcat(AMX* amx, const cell* params)
    {
        cell* destination = nullptr;
        amx_GetAddr(amx, params[1], &destination);
        const std::string text = GetString(amx, params[1]) + GetString(amx, params[2]);
        amx_SetString(destination, text.c_str(), 0, 0, static_cast<std::size_t>(params[3]));
        return static_cast<cell>(text.size());
    }

    cell AMX_NATIVE_CALL s_heapspace(AMX* amx, const cell*)
    {
        return amx->stk - amx->hea;
    }

    cell AMX_NATIVE_CALL s_numargs(AMX* amx, const cell*)
    {
        const auto* data = Data(amx);
        return *reinterpret_cast<const cell*>(data + amx->frm + 2 * sizeof(cell)) / static_cast<cell>(sizeof(cell));
    }

    template <typename Operation>
    cell FloatResult(const cell* params, Operation operation)
    {
        float values[2] = {};
        std::memcpy(values, params + 1, static_cast<std::size_t>(params[0]) < sizeof(values) ? static_cast<std::size_t>(params[0]) : sizeof(values));
        const float value = operation(values[0], values[1]);
        cell result = 0;
        std::memcpy(&result, &value, sizeof(result));
        return result;
    }

    cell AMX_NATIVE_CALL s_float(AMX*, const cell* params)
    {
        const float value = static_cast<float>(params[1]);
        cell result = 0;
        std::memcpy(&result, &value, sizeof(result));
        return result;
    }

    cell AMX_NATIVE_CALL s_floatadd(AMX*, const cell* p) { return FloatResult(p, [](float a, float b) { return a + b; }); }
    cell AMX_NATIVE_CALL s_floatsub(AMX*, const cell* p) { return FloatResult(p, [](float a, float b) { return a - b; }); }
    cell AMX_NATIVE_CALL s_floatmul(AMX*, const cell* p) { return FloatResult(p, [](float a, float b) { return a * b; }); }
    cell AMX_NATIVE_CALL s_floatdiv(AMX*, const cell* p) { return FloatResult(p, [](float a, float b) { return a / b; }); }
    cell AMX_NATIVE_CALL s_floatabs(AMX*, const cell* p) { return FloatResult(p, [](float a, float) { return std::fabs(a); }); }

    cell AMX_NATIVE_CALL s_floatcmp(AMX*, const cell* params)
    {
        float values[2];
        std::memcpy(values, params + 1, sizeof(values));
        return values[0] == values[1] ? 0 : values[0] > values[1] ? 1 : -1;
    }

    const AMX_NATIVE_INFO kScriptNatives[] = {{"printf", s_printf}, {"format", s_format}, {"GetTickCount", s_zero}, {"SetTimer", s_zero},
        {"GetMaxPlayers", s_maxplayers}, {"CallLocalFunction", s_calllocal}, {"strlen", s_strlen}, {"strcmp", s_strcmp}, {"strcat", s_strcat},
        {"heapspace", s_heapspace}, {"numargs", s_numargs}, {"float", s_float}, {"floatadd", s_floatadd}, {"floatsub", s_floatsub}, {"floatmul", s_floatmul},
        {"floatdiv", s_floatdiv}, {"floatabs", s_floatabs}, {"floatcmp", s_floatcmp}, {nullptr, nullptr}};

    /*
        both engines get the same block, so an address that ends up in a
        register or in memory is the same in both runs.
    */
    std::vector<uint64_t> g_block;

    bool Load(const std::vector<unsigned char>& image, const AMX_NATIVE_INFO* natives, AMX& amx)
    {
        if (image.size() < sizeof(AMX_HEADER))
            return false;
        AMX_HEADER header;
        std::memcpy(&header, image.data(), sizeof(header));
        if (header.stp <= 0 || static_cast<std::size_t>(header.stp) < image.size())
            return false;

        const std::size_t words = static_cast<std::size_t>(header.stp) / sizeof(uint64_t) + 1;
        if (g_block.size() < words)
            g_block.resize(words);
        std::memset(g_block.data(), 0, words * sizeof(uint64_t));
        std::memcpy(g_block.data(), image.data(), image.size());

        std::memset(&amx, 0, sizeof(amx));
        int error = amx_Init(&amx, g_block.data());
        if (error == AMX_ERR_NONE)
            error = amx_Register(&amx, natives, -1);
        if (error != AMX_ERR_NONE)
        {
            std::fprintf(stderr, "cannot load the image: error %d\n", error);
            if (error == AMX_ERR_NOTFOUND)
            {
                auto* base = reinterpret_cast<unsigned char*>(g_block.data());
                for (int32_t at = header.natives; at < header.libraries; at += header.defsize)
                {
                    const auto* entry = reinterpret_cast<const AMX_FUNCSTUBNT*>(base + at);
                    if (entry->address == 0)
                        std::fprintf(stderr, "  missing native %s\n", reinterpret_cast<const char*>(base + entry->nameofs));
                }
            }
            return false;
        }

        /* what Hook_amx_Exec learns from the host in main.cpp */
        const cell first = *reinterpret_cast<const cell*>(amx.base + header.cod);
        if (first >= 0 && first <= 157)
        {
            MarkHostOpcodeStreamNumeric();
        }
        else
        {
            const int flags = amx.flags;
            cell table = 0;
            amx.flags |= AMX_FLAG_BROWSE;
            amx_Exec(&amx, &table, 0);
            amx.flags = flags;
            ConfigureHostOpcodeTable(reinterpret_cast<const cell*>(static_cast<uintptr_t>(static_cast<ucell>(table))), 158);
        }
        return true;
    }

    void ExecAndResume(AMX& amx, int index)
    {
        cell value = 0;
        int error = ExecRecorded(&amx, &value, index);
        for (int i = 0; error == AMX_ERR_SLEEP && i < kMaxResumes; ++i)
            error = ExecRecorded(&amx, &value, AMX_EXEC_CONT);
        amx.error = AMX_ERR_NONE;
        if (error == AMX_ERR_SLEEP)
        {
            /* give up on it, as a server that unloads the script would */
            amx.stk = amx.reset_stk;
            amx.hea = amx.reset_hea;
        }
    }

    void Begin(AMX& amx, Engine engine, Result& result)
    {
        result = {};
        g_result = &result;
        g_engine = engine;
        g_depth = 0;
        if (engine == Engine::Jit)
            g_pawnJITRuntime.OnLoad(&amx);
    }

    void End(AMX& amx, Engine engine, Result& result)
    {
        VisitLiveCells(&amx, [&result](cell value) { result.memory.push_back(value); });
        if (engine == Engine::Jit)
            g_pawnJITRuntime.OnUnload(&amx);
        g_result = nullptr;
    }
}

bool RunImage(const std::vector<unsigned char>& image, const std::vector<Call>& calls, Engine engine, Result& result)
{
    AMX amx;
    if (!Load(image, kFuzzNatives, amx))
        return false;

    Begin(amx, engine, result);
    for (const Call& call : calls)
    {
        for (std::size_t i = call.params.size(); i > 0; --i)
            amx_Push(&amx, call.params[i - 1]);
        ExecAndResume(amx, call.index);
    }
    End(amx, engine, result);
    return true;
}

bool RunScript(const std::vector<unsigned char>& image, Engine engine, Result& result)
{
    AMX amx;
    if (!Load(image, kScriptNatives, amx))
        return false;

    Begin(amx, engine, result);
    for (const char* name : {"OnGameModeInit", "", "PawnJIT_Timer", "PawnJIT_Final"})
    {
        int index = AMX_EXEC_MAIN;
        if (*name == '\0' || amx_FindPublic(&amx, name, &index) == AMX_ERR_NONE)
            ExecAndResume(amx, index);
    }
    End(amx, engine, result);
    return true;
}

std::string Compare(const Result& reference, const Result& jit)
{
    char text[512];
    for (std::size_t i = 0; i < reference.output.size() || i < jit.output.size(); ++i)
    {
        const std::string left = i < reference.output.size() ? reference.output[i] : "(nothing)";
        const std::string right = i < jit.output.size() ? jit.output[i] : "(nothing)";
        if (left != right)
            return "output line " + std::to_string(i) + "\n    vm : " + left + "\n    jit: " + right;
    }
    for (std::size_t i = 0; i < reference.events.size() && i < jit.events.size(); ++i)
    {
        const Event& a = reference.events[i];
        const Event& b = jit.events[i];
        if (a == b)
            continue;
        std::snprintf(text, sizeof(text), "native call %u\n    vm : %s cip %d frm %d stk %d hea %d memory %08x\n    jit: %s cip %d frm %d stk %d hea %d memory %08x",
            static_cast<unsigned>(i), kFuzzNativeNames[a.native], a.cip, a.frm, a.stk, a.hea, a.memory, kFuzzNativeNames[b.native], b.cip, b.frm, b.stk, b.hea, b.memory);
        return text;
    }
    for (std::size_t i = 0; i < reference.calls.size() || i < jit.calls.size(); ++i)
    {
        const std::string left = i < reference.calls.size() ? reference.calls[i] : "(nothing)";
        const std::string right = i < jit.calls.size() ? jit.calls[i] : "(nothing)";
        if (left != right)
            return "finished call " + std::to_string(i) + "\n    vm : " + left + "\n    jit: " + right;
    }
    if (reference.events.size() != jit.events.size())
        return "the number of native calls";
    for (std::size_t i = 0; i < reference.memory.size() && i < jit.memory.size(); ++i)
    {
        if (reference.memory[i] != jit.memory[i])
        {
            std::snprintf(text, sizeof(text), "live cell %u\n    vm : %d\n    jit: %d", static_cast<unsigned>(i), reference.memory[i], jit.memory[i]);
            return text;
        }
    }
    return reference.memory.size() != jit.memory.size() ? "the size of the live memory" : "";
}

int main(int argc, char** argv)
{
    if (!InitializePawnJITFaultContainment())
        return 2;

#if defined(_WIN32)
    SetUnhandledExceptionFilter([](EXCEPTION_POINTERS* pointers) -> LONG {
        std::printf("CRASH seed %u in the %s: code %08lx at %p, vm.exe is at %p\n", static_cast<unsigned>(g_currentSeed), g_engine == Engine::Jit ? "jit" : "vm",
            pointers->ExceptionRecord->ExceptionCode, pointers->ExceptionRecord->ExceptionAddress, static_cast<void*>(GetModuleHandleW(nullptr)));
        std::fflush(stdout);
        std::_Exit(4);
    });
#endif

    std::thread([] {
        for (uint32_t last = ~0u;;)
        {
            std::this_thread::sleep_for(std::chrono::seconds(20));
            const uint32_t now = g_heartbeat.load() + g_currentSeed;
            if (now == last)
            {
                std::printf("HANG seed %u\n", static_cast<unsigned>(g_currentSeed));
                std::fflush(stdout);
                std::_Exit(3);
            }
            last = now;
        }
    }).detach();

    const std::string mode = argc > 1 ? argv[1] : "";
    if (mode == "fuzz" && argc >= 4)
    {
        const int status = Fuzz(static_cast<uint32_t>(std::strtoul(argv[2], nullptr, 10)), static_cast<uint32_t>(std::strtoul(argv[3], nullptr, 10)), argc > 4);
        std::fflush(stdout);
        std::_Exit(status);
    }
    if (mode == "run" && argc >= 3)
    {
        std::ifstream file(argv[2], std::ios::binary);
        const std::vector<unsigned char> image{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
        Result reference;
        Result jit;
        const auto start = std::chrono::steady_clock::now();
        if (!RunScript(image, Engine::Interpreter, reference))
            return 2;
        const auto middle = std::chrono::steady_clock::now();
        if (!RunScript(image, Engine::Jit, jit))
            return 2;
        const auto end = std::chrono::steady_clock::now();
        for (const std::string& line : jit.output)
            std::printf("%s\n", line.c_str());
        const std::string difference = Compare(reference, jit);
        const auto milliseconds = [](auto duration) { return static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(duration).count()); };
        std::printf("vm %d ms, jit %d ms with the compilation\n", milliseconds(middle - start), milliseconds(end - middle));
        std::printf("jit runs %u, left to the vm %u\n%s\n", jit.jitRuns, jit.vmFallbacks, difference.empty() ? "same as the vm" : ("DIFFERS: " + difference).c_str());
        std::fflush(stdout);
        std::_Exit(difference.empty() && jit.jitRuns != 0 ? 0 : 1);
    }

    std::printf("usage: vm run <script.amx>\n       vm fuzz <first seed> <count> [keep going]\n");
    return 2;
}
