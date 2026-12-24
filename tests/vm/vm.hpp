/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 *
 * The original code is copyright (c) 2026, 1therealcloud.
 */

#pragma once

#include "../../source/runtime.hpp"

#include <string>
#include <vector>

/*
    runs one AMX image under the reference interpreter and under PawnJIT and
    compares everything a script or a native can observe.
*/

/* what a native saw when it was called */
struct Event
{
    cell native = 0;
    cell cip = 0;
    cell frm = 0;
    cell stk = 0;
    cell hea = 0;
    uint32_t memory = 0;

    bool operator==(const Event& other) const
    {
        return native == other.native && cip == other.cip && frm == other.frm && stk == other.stk && hea == other.hea && memory == other.memory;
    }
};

struct Result
{
    std::vector<Event> events;
    /* one line per finished amx_Exec: error, retval and registers */
    std::vector<std::string> calls;
    std::vector<std::string> output;
    std::vector<cell> memory;
    unsigned jitRuns = 0;
    unsigned vmFallbacks = 0;
};

struct Call
{
    int index = 0;
    std::vector<cell> params;
};

enum class Engine
{
    Interpreter,
    Jit,
};

/* the natives of the generated programs, in table order */
enum FuzzNative : cell
{
    NATIVE_TRACE,
    NATIVE_SET_REF,
    NATIVE_MUTATE,
    NATIVE_REENTER,
    NATIVE_FAIL,
    NATIVE_SLEEP,
    NATIVE_ALLOT,
    NATIVE_COUNT,
};
extern const char* const kFuzzNativeNames[NATIVE_COUNT];

bool RunImage(const std::vector<unsigned char>& image, const std::vector<Call>& calls, Engine engine, Result& result);
bool RunScript(const std::vector<unsigned char>& image, Engine engine, Result& result);
/* empty when both runs are the same */
std::string Compare(const Result& reference, const Result& jit);

int Fuzz(uint32_t firstSeed, uint32_t count, bool keepGoing);
/* set while a program runs, so that a crash or a hang can name it */
extern volatile uint32_t g_currentSeed;
