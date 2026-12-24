/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 *
 * The original code is copyright (c) 2026, 1therealcloud.
 */

#include "vm.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>

/*
    generates programs that always end and only touch valid memory, so the
    interpreter and the JIT must agree on all of it. a program is a tree of
    statements that leave the stack as it was, so any of them can be removed
    to make a failing program smaller.
*/

namespace
{
    /* data segment, in cells. indexes only grow, so the counters are below the arrays */
    constexpr cell kScalars = 16;
    constexpr cell kGlobalCounter = 16;
    constexpr cell kFuel = 20;
    constexpr cell kArray = 24;
    constexpr cell kArrayCells = 16;
    constexpr cell kDataCells = 72;
    constexpr cell kStackCells = 2048;

    /* frame: four scalars, a counter per loop depth, an array of eight cells */
    constexpr int kLocals = 4;
    constexpr int kMaxLoopDepth = 3;
    constexpr cell kLocalArray = -15 * 4;
    constexpr int kFrameCells = 15;
    constexpr int kParams = 3;

    constexpr uint64_t kMaxCost = 60000;
    constexpr cell kInitialFuel = 40;

    const char* const kNames[] = {"none", "load.pri", "load.alt", "load.s.pri", "load.s.alt", "lref.pri", "lref.alt", "lref.s.pri", "lref.s.alt", "load.i", "lodb.i",
        "const.pri", "const.alt", "addr.pri", "addr.alt", "stor.pri", "stor.alt", "stor.s.pri", "stor.s.alt", "sref.pri", "sref.alt", "sref.s.pri", "sref.s.alt",
        "stor.i", "strb.i", "lidx", "lidx.b", "idxaddr", "idxaddr.b", "align.pri", "align.alt", "lctrl", "sctrl", "move.pri", "move.alt", "xchg", "push.pri",
        "push.alt", "push.r", "push.c", "push", "push.s", "pop.pri", "pop.alt", "stack", "heap", "proc", "ret", "retn", "call", "call.pri", "jump", "jrel", "jzer",
        "jnz", "jeq", "jneq", "jless", "jleq", "jgrtr", "jgeq", "jsless", "jsleq", "jsgrtr", "jsgeq", "shl", "shr", "sshr", "shl.c.pri", "shl.c.alt", "shr.c.pri",
        "shr.c.alt", "smul", "sdiv", "sdiv.alt", "umul", "udiv", "udiv.alt", "add", "sub", "sub.alt", "and", "or", "xor", "not", "neg", "invert", "add.c", "smul.c",
        "zero.pri", "zero.alt", "zero", "zero.s", "sign.pri", "sign.alt", "eq", "neq", "less", "leq", "grtr", "geq", "sless", "sleq", "sgrtr", "sgeq", "eq.c.pri",
        "eq.c.alt", "inc.pri", "inc.alt", "inc", "inc.s", "inc.i", "dec.pri", "dec.alt", "dec", "dec.s", "dec.i", "movs", "cmps", "fill", "halt", "bounds",
        "sysreq.pri", "sysreq.c", "file", "line", "symbol", "srange", "jump.pri", "switch", "casetbl", "swap.pri", "swap.alt", "push.adr", "nop", "sysreq.n",
        "symtag", "break", "push2.c", "push2", "push2.s", "push2.adr", "push3.c", "push3", "push3.s", "push3.adr", "push4.c", "push4", "push4.s", "push4.adr",
        "push5.c", "push5", "push5.s", "push5.adr", "load.both", "load.s.both", "const", "const.s"};

    struct Operand
    {
        cell value = 0;
        int label = -1;
    };

    struct Statement;
    using Block = std::vector<std::shared_ptr<Statement>>;

    struct Part
    {
        /* an instruction, a label definition or a nested block */
        Opcode opcode = Opcode::NONE;
        std::vector<Operand> operands;
        int label = -1;
        std::shared_ptr<Block> block;
    };

    struct Statement
    {
        std::vector<Part> parts;
    };

    struct Function
    {
        int label = -1;
        std::vector<Part> prologue;
        Block body;
        std::vector<Part> epilogue;
        uint64_t cost = 0;
    };

    struct Program
    {
        std::vector<Function> functions;
        std::vector<int> publics;
        std::vector<cell> data;
        std::vector<Call> calls;
    };

    class Random
    {
    public:
        explicit Random(uint32_t seed)
            : state_(seed)
        {
            /* neighbouring seeds must not share a part of the sequence */
            const uint64_t high = Next();
            state_ = (high << 32 | Next()) ^ seed;
        }

        uint32_t Next()
        {
            uint64_t value = state_ += 0x9E3779B97F4A7C15ull;
            value = (value ^ (value >> 30)) * 0xBF58476D1CE4E5B9ull;
            value = (value ^ (value >> 27)) * 0x94D049BB133111EBull;
            return static_cast<uint32_t>(value >> 32);
        }

        int Below(int limit) { return static_cast<int>(Next() % static_cast<uint32_t>(limit)); }
        bool Chance(int percent) { return Below(100) < percent; }

        template <typename T>
        T Pick(std::initializer_list<T> values)
        {
            return values.begin()[Below(static_cast<int>(values.size()))];
        }

    private:
        uint64_t state_;
    };

    class Generator
    {
    public:
        explicit Generator(uint32_t seed)
            : random_(seed)
        {
        }

        Program Make()
        {
            const int count = 2 + random_.Below(5);
            program_.functions.resize(static_cast<std::size_t>(count));
            for (Function& function : program_.functions)
                function.label = NewLabel();

            /* a function only calls the ones after it, so there is no recursion */
            for (int i = count - 1; i >= 0; --i)
                MakeFunction(i);

            program_.publics.push_back(0);
            if (count > 3)
                program_.publics.push_back(1);
            program_.publics.push_back(count - 1);

            for (cell i = 0; i < kDataCells; ++i)
                program_.data.push_back(i < kGlobalCounter || i >= kArray ? Value() : 0);
            program_.data[kFuel] = kInitialFuel;

            const int calls = 2 + random_.Below(3);
            for (int i = 0; i < calls; ++i)
            {
                Call call;
                call.index = random_.Below(static_cast<int>(program_.publics.size()));
                call.params = {Value(), Value(), 4 * random_.Below(kScalars)};
                program_.calls.push_back(call);
            }
            return std::move(program_);
        }

    private:
        int NewLabel() { return labels_++; }

        cell Value()
        {
            switch (random_.Below(6))
            {
                case 0:
                    return random_.Pick<cell>({0, 1, -1, 2, 7, 8, 16, 31, 32, 33, 127, 128, 255, 256, 65535, 65536});
                case 1:
                    return random_.Pick<cell>({INT32_MAX, INT32_MIN, INT32_MIN + 1, INT32_MAX - 1, 0x40000000, 0x55555555});
                case 2:
                    return static_cast<cell>(random_.Next());
                default:
                    return random_.Below(40) - 10;
            }
        }

        cell Global() { return 4 * random_.Below(kScalars); }
        cell Local() { return -4 * (1 + random_.Below(kLocals)); }
        cell Counter(int depth) const { return -4 * (kLocals + 1 + depth); }
        /* a local or a value parameter */
        cell Frame() { return random_.Chance(25) ? 12 + 4 * random_.Below(kParams - 1) : Local(); }
        /* the parameter that is a reference */
        static cell Reference() { return 12 + 4 * (kParams - 1); }

        void Emit(std::vector<Part>& parts, Opcode opcode, std::initializer_list<cell> operands = {})
        {
            Part part;
            part.opcode = opcode;
            for (cell value : operands)
                part.operands.push_back({value, -1});
            parts.push_back(std::move(part));
        }

        void EmitTo(std::vector<Part>& parts, Opcode opcode, int label)
        {
            Part part;
            part.opcode = opcode;
            part.operands.push_back({0, label});
            parts.push_back(std::move(part));
        }

        void Define(std::vector<Part>& parts, int label)
        {
            Part part;
            part.label = label;
            parts.push_back(std::move(part));
        }

        void Nest(std::vector<Part>& parts, Block block)
        {
            Part part;
            part.block = std::make_shared<Block>(std::move(block));
            parts.push_back(std::move(part));
        }

        void MakeFunction(int index)
        {
            Function& function = program_.functions[static_cast<std::size_t>(index)];
            function_ = index;
            loopDepth_ = 0;
            counters_.clear();

            Emit(function.prologue, Opcode::PROC);
            if (random_.Chance(50))
            {
                for (int i = 0; i < kFrameCells; ++i)
                    Emit(function.prologue, Opcode::PUSH_C, {i < kLocals && random_.Chance(50) ? Value() : 0});
            }
            else
            {
                Emit(function.prologue, Opcode::STACK, {-4 * kFrameCells});
                Emit(function.prologue, Opcode::ZERO_PRI);
                Emit(function.prologue, Opcode::ADDR_ALT, {-4 * kFrameCells});
                Emit(function.prologue, Opcode::FILL, {4 * kFrameCells});
            }

            cost_ = kFrameCells + 4;
            multiplier_ = 1;
            /* small ones without loops are what gets inlined */
            const bool leaf = index != 0 && random_.Chance(40);
            leaf_ = leaf;
            function.body = MakeBlock(leaf ? 1 + random_.Below(4) : 3 + random_.Below(10), 0);

            if (random_.Chance(70))
                Emit(function.epilogue, Opcode::LOAD_S_PRI, {Frame()});
            Emit(function.epilogue, Opcode::STACK, {4 * kFrameCells});
            Emit(function.epilogue, Opcode::RETN);
            function.cost = cost_;
        }

        Block MakeBlock(int count, int depth)
        {
            Block block;
            for (int i = 0; i < count; ++i)
            {
                auto statement = std::make_shared<Statement>();
                MakeStatement(statement->parts, depth);
                block.push_back(std::move(statement));
            }

            /* a goto over some of the statements */
            if (block.size() >= 3 && random_.Chance(12))
            {
                const int label = NewLabel();
                const int from = random_.Below(static_cast<int>(block.size()) - 1);
                const int to = from + 1 + random_.Below(static_cast<int>(block.size()) - from - 1);
                Define(block[static_cast<std::size_t>(to)]->parts, label);
                Condition(block[static_cast<std::size_t>(from)]->parts, label);
            }
            return block;
        }

        void Condition(std::vector<Part>& parts, int target)
        {
            if (random_.Chance(70))
                Load(parts, true);
            const int kind = random_.Below(4);
            if (kind == 0)
            {
                EmitTo(parts, random_.Pick({Opcode::JZER, Opcode::JNZ}), target);
                return;
            }
            if (random_.Chance(75))
                random_.Chance(50) ? Emit(parts, Opcode::CONST_ALT, {Value()}) : Load(parts, false);
            if (kind == 1)
            {
                Emit(parts, Compare());
                if (random_.Chance(20))
                    Emit(parts, Opcode::NOT);
                EmitTo(parts, random_.Pick({Opcode::JZER, Opcode::JNZ}), target);
                return;
            }
            EmitTo(parts, static_cast<Opcode>(static_cast<cell>(Opcode::JEQ) + random_.Below(10)), target);
        }

        Opcode Compare() { return static_cast<Opcode>(static_cast<cell>(Opcode::EQ) + random_.Below(10)); }

        void Load(std::vector<Part>& parts, bool pri)
        {
            switch (random_.Below(6))
            {
                case 0:
                case 1:
                    return Emit(parts, pri ? Opcode::LOAD_PRI : Opcode::LOAD_ALT, {Global()});
                case 2:
                case 3:
                    return Emit(parts, pri ? Opcode::LOAD_S_PRI : Opcode::LOAD_S_ALT, {Frame()});
                case 4:
                    return Emit(parts, pri ? Opcode::LREF_S_PRI : Opcode::LREF_S_ALT, {Reference()});
                default:
                    return Emit(parts, pri ? Opcode::CONST_PRI : Opcode::CONST_ALT, {Value()});
            }
        }

        void Store(std::vector<Part>& parts, bool pri)
        {
            switch (random_.Below(5))
            {
                case 0:
                case 1:
                    return Emit(parts, pri ? Opcode::STOR_PRI : Opcode::STOR_ALT, {Global()});
                case 2:
                case 3:
                    return Emit(parts, pri ? Opcode::STOR_S_PRI : Opcode::STOR_S_ALT, {Frame()});
                default:
                    return Emit(parts, pri ? Opcode::SREF_S_PRI : Opcode::SREF_S_ALT, {Reference()});
            }
        }

        /* one instruction that works on the registers or on a scalar */
        void Simple(std::vector<Part>& parts)
        {
            switch (random_.Below(16))
            {
                case 0:
                case 1:
                    return Load(parts, random_.Chance(60));
                case 2:
                case 3:
                    return Store(parts, random_.Chance(70));
                case 4:
                    return Emit(parts, random_.Pick({Opcode::ADD, Opcode::SUB, Opcode::SUB_ALT, Opcode::AND, Opcode::OR, Opcode::XOR, Opcode::SMUL, Opcode::UMUL}));
                case 5:
                    return Emit(parts, random_.Pick({Opcode::NOT, Opcode::NEG, Opcode::INVERT, Opcode::SIGN_PRI, Opcode::SIGN_ALT, Opcode::INC_PRI, Opcode::INC_ALT,
                                           Opcode::DEC_PRI, Opcode::DEC_ALT}));
                case 6:
                    return Emit(parts, random_.Pick({Opcode::ADD_C, Opcode::SMUL_C, Opcode::EQ_C_PRI, Opcode::EQ_C_ALT}), {Value()});
                case 7:
                    return Emit(parts, random_.Pick({Opcode::SHL_C_PRI, Opcode::SHL_C_ALT, Opcode::SHR_C_PRI, Opcode::SHR_C_ALT}), {random_.Below(random_.Chance(90) ? 32 : 70)});
                case 8:
                    return Emit(parts, random_.Pick({Opcode::SHL, Opcode::SHR, Opcode::SSHR}));
                case 9:
                    return Emit(parts, Compare());
                case 10:
                    return Emit(parts, random_.Pick({Opcode::MOVE_PRI, Opcode::MOVE_ALT, Opcode::XCHG, Opcode::ZERO_PRI, Opcode::ZERO_ALT}));
                case 11:
                    return Emit(parts, random_.Pick({Opcode::INC, Opcode::DEC, Opcode::ZERO}), {Global()});
                case 12:
                    return Emit(parts, random_.Pick({Opcode::INC_S, Opcode::DEC_S, Opcode::ZERO_S}), {Frame()});
                case 13:
                    if (random_.Chance(50))
                        return Emit(parts, Opcode::CONST_OP, {Global(), Value()});
                    return Emit(parts, Opcode::CONST_S, {Frame(), Value()});
                case 14:
                    if (random_.Chance(50))
                        return Emit(parts, Opcode::LOAD_BOTH, {Global(), Global()});
                    return Emit(parts, Opcode::LOAD_S_BOTH, {Frame(), Frame()});
                default:
                    return Emit(parts, random_.Pick({Opcode::ALIGN_PRI, Opcode::ALIGN_ALT}), {random_.Pick<cell>({1, 2, 4})});
            }
        }

        void Divide(std::vector<Part>& parts)
        {
            const bool reverse = random_.Chance(50);
            Load(parts, !reverse);
            /* the interpreter itself crashes on INT_MIN / -1 */
            if (random_.Chance(3))
            {
                Emit(parts, reverse ? Opcode::ZERO_PRI : Opcode::ZERO_ALT);
            }
            else if (random_.Chance(60))
            {
                cell divisor = Value();
                Emit(parts, reverse ? Opcode::CONST_PRI : Opcode::CONST_ALT, {divisor != 0 && divisor != -1 ? divisor : 3});
            }
            else if (reverse)
            {
                Emit(parts, Opcode::LOAD_PRI, {Global()});
                Emit(parts, Opcode::SHL_C_PRI, {2});
                Emit(parts, Opcode::INC_PRI);
            }
            else
            {
                Emit(parts, Opcode::LOAD_ALT, {Global()});
                Emit(parts, Opcode::SHL_C_ALT, {2});
                Emit(parts, Opcode::INC_ALT);
            }
            Emit(parts, reverse ? random_.Pick({Opcode::SDIV_ALT, Opcode::UDIV_ALT}) : random_.Pick({Opcode::SDIV, Opcode::UDIV}));
            if (random_.Chance(50))
                Emit(parts, Opcode::MOVE_PRI);
            if (random_.Chance(70))
                Store(parts, true);
        }

        /* an index below the size of the smaller array */
        void Index(std::vector<Part>& parts, cell cells)
        {
            if (!counters_.empty() && random_.Chance(65))
            {
                const auto counter = counters_[static_cast<std::size_t>(random_.Below(static_cast<int>(counters_.size())))];
                Emit(parts, counter.second ? Opcode::LOAD_PRI : Opcode::LOAD_S_PRI, {counter.first});
                if (random_.Chance(25))
                    Emit(parts, Opcode::ADD_C, {random_.Below(4) - 1});
                Emit(parts, Opcode::BOUNDS, {random_.Chance(85) ? cells - 1 : random_.Below(cells)});
                return;
            }
            if (random_.Chance(40))
            {
                Emit(parts, Opcode::CONST_PRI, {random_.Below(cells)});
                if (random_.Chance(50))
                    Emit(parts, Opcode::BOUNDS, {cells - 1});
                return;
            }
            Load(parts, true);
            Emit(parts, Opcode::CONST_ALT, {cells - 1});
            Emit(parts, Opcode::AND);
            if (random_.Chance(30))
                Emit(parts, Opcode::BOUNDS, {random_.Chance(90) ? cells - 1 : random_.Below(cells)});
        }

        cell ArrayBase(std::vector<Part>& parts, bool local)
        {
            if (local)
                Emit(parts, Opcode::ADDR_ALT, {kLocalArray});
            else
                Emit(parts, Opcode::CONST_ALT, {4 * (kArray + kArrayCells * random_.Below(2))});
            return 0;
        }

        void Array(std::vector<Part>& parts)
        {
            const bool local = random_.Chance(40);
            Index(parts, local ? 8 : kArrayCells);
            ArrayBase(parts, local);
            switch (random_.Below(6))
            {
                case 0:
                    Emit(parts, Opcode::LIDX);
                    break;
                case 1:
                    Emit(parts, Opcode::LIDX_B, {2});
                    break;
                case 2:
                    Emit(parts, random_.Chance(50) ? Opcode::IDXADDR : Opcode::IDXADDR_B, {});
                    if (parts.back().opcode == Opcode::IDXADDR_B)
                        parts.back().operands.push_back({2, -1});
                    if (random_.Chance(50))
                        Emit(parts, Opcode::LOAD_I);
                    else
                        Emit(parts, Opcode::LODB_I, {random_.Pick<cell>({1, 2, 4})});
                    break;
                case 3:
                    Emit(parts, Opcode::IDXADDR);
                    Emit(parts, random_.Pick({Opcode::INC_I, Opcode::DEC_I}));
                    break;
                default:
                    Emit(parts, Opcode::IDXADDR);
                    Emit(parts, Opcode::MOVE_ALT);
                    Load(parts, true);
                    if (random_.Chance(75))
                        Emit(parts, Opcode::STOR_I);
                    else
                        Emit(parts, Opcode::STRB_I, {random_.Pick<cell>({1, 2, 4})});
                    break;
            }
            if (random_.Chance(50))
                Store(parts, true);
        }

        void Address(std::vector<Part>& parts, bool pri, cell& room)
        {
            const int kind = random_.Below(4);
            if (kind == 0)
            {
                Emit(parts, pri ? Opcode::ADDR_PRI : Opcode::ADDR_ALT, {kLocalArray});
                room = 8 * 4;
            }
            else if (kind == 1)
            {
                const cell at = random_.Below(kScalars);
                Emit(parts, pri ? Opcode::CONST_PRI : Opcode::CONST_ALT, {at * 4});
                room = (kScalars - at) * 4;
            }
            else
            {
                const cell at = random_.Below(2 * kArrayCells);
                Emit(parts, pri ? Opcode::CONST_PRI : Opcode::CONST_ALT, {(kArray + at) * 4});
                room = (2 * kArrayCells - at) * 4;
            }
        }

        void Bulk(std::vector<Part>& parts)
        {
            cell source = 0;
            cell destination = 0;
            const int kind = random_.Below(3);
            if (kind == 0)
            {
                Load(parts, true);
                Address(parts, false, destination);
                Emit(parts, Opcode::FILL, {4 * (1 + random_.Below(destination / 4))});
                return;
            }
            Address(parts, true, source);
            Address(parts, false, destination);
            cell bytes = 1 + random_.Below(std::min(source, destination));
            if (random_.Chance(80))
                bytes = std::max<cell>(4, bytes & ~3);
            if (kind == 1)
            {
                /* memcpy: the result for blocks that overlap is not defined */
                const cell from = parts[parts.size() - 2].operands[0].value;
                const cell to = parts.back().operands[0].value;
                const bool sameKind = (parts[parts.size() - 2].opcode == Opcode::ADDR_PRI) == (parts.back().opcode == Opcode::ADDR_ALT);
                if (sameKind && from != to)
                    bytes = std::min<cell>(bytes, from > to ? from - to : to - from);
                Emit(parts, Opcode::MOVS, {bytes});
                return;
            }
            Emit(parts, Opcode::CMPS, {bytes});
            /* only the sign of memcmp is defined */
            Emit(parts, Opcode::ZERO_ALT);
            Emit(parts, random_.Pick({Opcode::SLESS, Opcode::SGRTR, Opcode::EQ}));
            if (random_.Chance(50))
                Store(parts, true);
        }

        void PushValue(std::vector<Part>& parts)
        {
            switch (random_.Below(5))
            {
                case 0:
                    return Emit(parts, Opcode::PUSH_C, {Value()});
                case 1:
                    return Emit(parts, Opcode::PUSH, {Global()});
                case 2:
                    return Emit(parts, Opcode::PUSH_S, {Frame()});
                case 3:
                    return Emit(parts, Opcode::PUSH_ALT);
                default:
                    if (random_.Chance(50))
                        Load(parts, true);
                    return Emit(parts, Opcode::PUSH_PRI);
            }
        }

        void PushReference(std::vector<Part>& parts)
        {
            switch (random_.Below(4))
            {
                case 0:
                    return Emit(parts, Opcode::PUSH_ADR, {Local()});
                case 1:
                    return Emit(parts, Opcode::PUSH_S, {Reference()});
                case 2:
                    Emit(parts, Opcode::ADDR_PRI, {Local()});
                    return Emit(parts, Opcode::PUSH_PRI);
                default:
                    return Emit(parts, Opcode::PUSH_C, {Global()});
            }
        }

        void CallFunction(std::vector<Part>& parts)
        {
            const int count = static_cast<int>(program_.functions.size());
            if (function_ + 1 >= count)
                return Simple(parts);
            const int target = function_ + 1 + random_.Below(count - function_ - 1);
            const Function& callee = program_.functions[static_cast<std::size_t>(target)];
            if (cost_ + multiplier_ * callee.cost > kMaxCost)
                return Simple(parts);
            cost_ += multiplier_ * callee.cost;

            PushReference(parts);
            PushValue(parts);
            if (random_.Chance(20))
            {
                Emit(parts, Opcode::PUSH2_C, {Value(), 4 * kParams});
            }
            else
            {
                PushValue(parts);
                Emit(parts, Opcode::PUSH_C, {4 * kParams});
            }
            if (random_.Chance(92))
            {
                EmitTo(parts, Opcode::CALL, callee.label);
            }
            else
            {
                EmitTo(parts, Opcode::CONST_PRI, callee.label);
                Emit(parts, Opcode::CALL_PRI);
            }
            if (random_.Chance(60))
                Store(parts, true);
        }

        void CallNative(std::vector<Part>& parts)
        {
            cost_ += multiplier_ * 60;
            int native = random_.Chance(40) ? NATIVE_TRACE : random_.Below(NATIVE_COUNT);
            if (native == NATIVE_REENTER)
            {
                const uint64_t cost = program_.functions.back().cost;
                if (function_ + 1 >= static_cast<int>(program_.functions.size()) || cost_ + multiplier_ * cost > kMaxCost)
                    native = NATIVE_TRACE;
                else
                    cost_ += multiplier_ * cost;
            }

            cell count = native == NATIVE_REENTER ? 2 : 1;
            if (native == NATIVE_TRACE)
                count = random_.Below(4);

            if (native == NATIVE_SET_REF)
            {
                PushReference(parts);
            }
            else
            {
                for (cell i = 0; i < count; ++i)
                    PushValue(parts);
            }

            /* the interpreter forgets to drop the arguments when a native sleeps in sysreq.n */
            if (native != NATIVE_SLEEP && random_.Chance(50))
            {
                Emit(parts, Opcode::SYSREQ_N, {native, 4 * count});
            }
            else
            {
                Emit(parts, Opcode::PUSH_C, {4 * count});
                if (random_.Chance(85))
                {
                    Emit(parts, Opcode::SYSREQ_C, {native});
                }
                else
                {
                    Emit(parts, Opcode::CONST_PRI, {native});
                    Emit(parts, Opcode::SYSREQ_PRI);
                }
                Emit(parts, Opcode::STACK, {4 * count + 4});
            }
            if (random_.Chance(60))
                Store(parts, true);
        }

        void Branch(std::vector<Part>& parts, int depth)
        {
            const int otherwise = NewLabel();
            Condition(parts, otherwise);
            Nest(parts, MakeBlock(1 + random_.Below(3), depth + 1));
            if (random_.Chance(50))
            {
                Define(parts, otherwise);
                return;
            }
            const int end = NewLabel();
            EmitTo(parts, Opcode::JUMP, end);
            Define(parts, otherwise);
            Nest(parts, MakeBlock(1 + random_.Below(3), depth + 1));
            Define(parts, end);
        }

        void Switch(std::vector<Part>& parts, int depth)
        {
            const int count = random_.Below(6);
            const int table = NewLabel();
            const int end = NewLabel();
            Load(parts, true);
            if (random_.Chance(60))
            {
                Emit(parts, Opcode::CONST_ALT, {7});
                Emit(parts, Opcode::AND);
            }
            EmitTo(parts, Opcode::SWITCH, table);

            std::vector<cell> values;
            cell value = random_.Chance(70) ? 0 : random_.Below(40) - 20;
            for (int i = 0; i < count; ++i)
            {
                values.push_back(value);
                value += random_.Chance(70) ? 1 : 1 + random_.Below(random_.Chance(80) ? 5 : 100000);
            }

            Part cases;
            cases.opcode = Opcode::CASETBL;
            cases.operands.push_back({count, -1});
            cases.operands.push_back({0, end});
            for (cell caseValue : values)
            {
                const int label = NewLabel();
                Define(parts, label);
                Nest(parts, MakeBlock(1 + random_.Below(2), depth + 1));
                if (random_.Chance(85))
                    EmitTo(parts, Opcode::JUMP, end);
                cases.operands.push_back({caseValue, -1});
                cases.operands.push_back({0, label});
            }
            EmitTo(parts, Opcode::JUMP, end);
            Define(parts, table);
            parts.push_back(std::move(cases));
            Define(parts, end);
        }

        void Loop(std::vector<Part>& parts, int depth)
        {
            const bool global = random_.Chance(25);
            const cell counter = global ? 4 * (kGlobalCounter + loopDepth_) : Counter(loopDepth_);
            /* functions share the global counters, so those loops need the fuel as well */
            const bool fuel = global || random_.Chance(20);
            const cell limit = 1 + random_.Below(18);
            const uint64_t turns = fuel ? static_cast<uint64_t>(kInitialFuel) : static_cast<uint64_t>(limit) + 1;
            if (cost_ + multiplier_ * turns * 40 > kMaxCost)
                return Simple(parts);

            const uint64_t outer = multiplier_;
            multiplier_ *= turns;
            const Opcode load = global ? Opcode::LOAD_PRI : Opcode::LOAD_S_PRI;
            const Opcode loadAlt = global ? Opcode::LOAD_ALT : Opcode::LOAD_S_ALT;
            const Opcode store = global ? Opcode::STOR_PRI : Opcode::STOR_S_PRI;
            const Opcode increment = global ? Opcode::INC : Opcode::INC_S;
            const Opcode decrement = global ? Opcode::DEC : Opcode::DEC_S;
            const int top = NewLabel();
            const int test = NewLabel();
            const int end = NewLabel();

            const bool down = random_.Chance(25);
            const cell first = down ? limit : random_.Chance(80) ? 0 : random_.Below(4);
            if (first == 0 && random_.Chance(40))
            {
                Emit(parts, global ? Opcode::ZERO : Opcode::ZERO_S, {counter});
            }
            else
            {
                Emit(parts, Opcode::CONST_PRI, {first});
                Emit(parts, store, {counter});
            }

            const auto burn = [&] {
                if (!fuel)
                    return;
                Emit(parts, Opcode::LOAD_PRI, {4 * kFuel});
                Emit(parts, Opcode::ZERO_ALT);
                EmitTo(parts, Opcode::JSLEQ, end);
                Emit(parts, Opcode::DEC, {4 * kFuel});
            };
            const auto step = [&] {
                if (down)
                    return Emit(parts, decrement, {counter});
                if (random_.Chance(70))
                    return Emit(parts, increment, {counter});
                Emit(parts, load, {counter});
                Emit(parts, Opcode::ADD_C, {1 + random_.Below(3)});
                Emit(parts, store, {counter});
            };
            const auto body = [&] {
                counters_.push_back({counter, global});
                ++loopDepth_;
                Nest(parts, MakeBlock(1 + random_.Below(4), depth + 1));
                --loopDepth_;
                counters_.pop_back();
            };
            /* leaves or repeats, depending on where it stands */
            const auto check = [&](int target, bool whenDone) {
                if (down && random_.Chance(50))
                {
                    Emit(parts, load, {counter});
                    EmitTo(parts, whenDone ? Opcode::JZER : Opcode::JNZ, target);
                    return;
                }
                if (random_.Chance(80))
                {
                    Emit(parts, load, {counter});
                    Emit(parts, Opcode::CONST_ALT, {down ? 0 : limit});
                    if (random_.Chance(60))
                    {
                        EmitTo(parts, down ? (whenDone ? Opcode::JSLEQ : Opcode::JSGRTR) : (whenDone ? Opcode::JSGEQ : Opcode::JSLESS), target);
                        return;
                    }
                    Emit(parts, down ? Opcode::SGRTR : Opcode::SLESS);
                    EmitTo(parts, whenDone ? Opcode::JZER : Opcode::JNZ, target);
                    return;
                }
                Emit(parts, Opcode::CONST_PRI, {down ? 0 : limit});
                Emit(parts, loadAlt, {counter});
                EmitTo(parts, down ? (whenDone ? Opcode::JSGEQ : Opcode::JSLESS) : (whenDone ? Opcode::JSLEQ : Opcode::JSGRTR), target);
            };

            switch (random_.Below(3))
            {
                case 0:
                    /* the for loop of the compiler */
                    EmitTo(parts, Opcode::JUMP, test);
                    Define(parts, top);
                    step();
                    Define(parts, test);
                    burn();
                    check(end, true);
                    body();
                    EmitTo(parts, Opcode::JUMP, top);
                    break;
                case 1:
                    /* while */
                    Define(parts, top);
                    burn();
                    check(end, true);
                    body();
                    step();
                    EmitTo(parts, Opcode::JUMP, top);
                    break;
                default:
                    /* do while */
                    Define(parts, top);
                    burn();
                    body();
                    step();
                    check(top, false);
                    break;
            }
            Define(parts, end);

            cost_ += multiplier_ * 8;
            multiplier_ = outer;
        }

        void OnStack(std::vector<Part>& parts, int depth)
        {
            const int count = 1 + random_.Below(3);
            for (int i = 0; i < count; ++i)
                PushValue(parts);
            if (random_.Chance(60))
                Nest(parts, MakeBlock(1 + random_.Below(2), depth + 1));
            if (random_.Chance(20))
                Emit(parts, random_.Pick({Opcode::SWAP_PRI, Opcode::SWAP_ALT}));
            for (int i = 0; i < count; ++i)
                Emit(parts, random_.Pick({Opcode::POP_PRI, Opcode::POP_ALT}));
        }

        void Macro(std::vector<Part>& parts)
        {
            const int count = 2 + random_.Below(4);
            const int kind = random_.Below(4);
            Part part;
            part.opcode = static_cast<Opcode>(static_cast<cell>(Opcode::PUSH2_C) + 4 * (count - 2) + kind);
            for (int i = 0; i < count; ++i)
                part.operands.push_back({kind == 0 ? Value() : kind == 1 ? Global() : kind == 2 ? Frame() : Local(), -1});
            parts.push_back(std::move(part));
            for (int i = 0; i < count; ++i)
                Emit(parts, random_.Pick({Opcode::POP_PRI, Opcode::POP_ALT}));
        }

        void OnHeap(std::vector<Part>& parts, int depth)
        {
            const cell cells = 1 + random_.Below(8);
            Emit(parts, Opcode::HEAP, {4 * cells});
            Load(parts, true);
            Emit(parts, Opcode::FILL, {4 * cells});
            Nest(parts, MakeBlock(1 + random_.Below(2), depth + 1));
            Emit(parts, Opcode::HEAP, {-4 * cells});
            /* what is left there is garbage, but the address is not */
        }

        void Rare(std::vector<Part>& parts)
        {
            switch (random_.Below(7))
            {
                case 0:
                    Emit(parts, Opcode::LCTRL, {random_.Pick<cell>({0, 1, 2, 3, 4, 5, 6})});
                    return;
                case 1:
                    Emit(parts, Opcode::LCTRL, {5});
                    return Emit(parts, Opcode::SCTRL, {5});
                case 2:
                    Emit(parts, Opcode::LCTRL, {4});
                    return Emit(parts, Opcode::SCTRL, {4});
                case 3:
                    Emit(parts, Opcode::NOP);
                    return Emit(parts, Opcode::BREAK);
                case 4:
                {
                    const int label = NewLabel();
                    EmitTo(parts, Opcode::CONST_PRI, label);
                    Emit(parts, Opcode::JUMP_PRI);
                    return Define(parts, label);
                }
                case 5:
                    Emit(parts, Opcode::CONST_PRI, {Global()});
                    if (random_.Chance(50))
                        Emit(parts, Opcode::MOVE_ALT);
                    else
                        Emit(parts, Opcode::LOAD_ALT, {Global()});
                    return Emit(parts, Opcode::LOAD_I);
                default:
                    if (random_.Chance(85))
                        return Simple(parts);
                    return Emit(parts, Opcode::HALT, {random_.Pick<cell>({0, 1, 5, AMX_ERR_SLEEP})});
            }
        }

        void Return(std::vector<Part>& parts)
        {
            const int skip = NewLabel();
            Condition(parts, skip);
            if (random_.Chance(60))
                Load(parts, true);
            /* the epilogue of the compiler: drop everything down to the frame */
            Emit(parts, Opcode::LCTRL, {5});
            Emit(parts, Opcode::SCTRL, {4});
            Emit(parts, Opcode::RETN);
            Define(parts, skip);
        }

        void MakeStatement(std::vector<Part>& parts, int depth)
        {
            cost_ += multiplier_ * 6;
            const int kind = random_.Below(100);
            const bool deep = depth >= 5;
            if (kind < 34)
            {
                const int count = 1 + random_.Below(5);
                for (int i = 0; i < count; ++i)
                    Simple(parts);
            }
            else if (kind < 39)
                Divide(parts);
            else if (kind < 53)
                Array(parts);
            else if (kind < 57)
                Bulk(parts);
            else if (kind < 64 && !leaf_)
                CallFunction(parts);
            else if (kind < 71 && !leaf_)
                CallNative(parts);
            else if (kind < 80 && !deep)
                Branch(parts, depth);
            else if (kind < 83 && !deep)
                Switch(parts, depth);
            else if (kind < 90 && !deep && loopDepth_ < kMaxLoopDepth)
                Loop(parts, depth);
            else if (kind < 93 && !deep)
                OnStack(parts, depth);
            else if (kind < 95)
                Macro(parts);
            else if (kind < 96 && !deep)
                OnHeap(parts, depth);
            else if (kind < 97)
                Return(parts);
            else if (kind < 99)
                Rare(parts);
            else
                Simple(parts);
        }

        Random random_;
        Program program_;
        int labels_ = 0;
        int function_ = 0;
        int loopDepth_ = 0;
        bool leaf_ = false;
        uint64_t cost_ = 0;
        uint64_t multiplier_ = 1;
        std::vector<std::pair<cell, bool>> counters_;
    };

    class Assembler
    {
    public:
        /* false when a label is gone, which happens while shrinking */
        bool Build(const Program& program, std::vector<unsigned char>& image, std::string* listing)
        {
            listing_ = listing;
            code_ = {static_cast<cell>(Opcode::HALT), 0};
            for (const Function& function : program.functions)
            {
                labels_[function.label] = At();
                Print("\n");
                EmitParts(function.prologue);
                EmitBlock(function.body);
                EmitParts(function.epilogue);
            }
            for (const auto& fix : fixes_)
            {
                const auto label = labels_.find(fix.second);
                if (label == labels_.end())
                    return false;
                code_[fix.first] = label->second;
            }
            Link(program, image);
            return true;
        }

    private:
        cell At() const { return static_cast<cell>(code_.size() * sizeof(cell)); }

        void Print(const std::string& text)
        {
            if (listing_ != nullptr)
                *listing_ += text;
        }

        void EmitBlock(const Block& block)
        {
            for (const auto& statement : block)
                EmitParts(statement->parts);
        }

        void EmitParts(const std::vector<Part>& parts)
        {
            for (const Part& part : parts)
            {
                if (part.block != nullptr)
                {
                    EmitBlock(*part.block);
                    continue;
                }
                if (part.opcode == Opcode::NONE)
                {
                    labels_[part.label] = At();
                    Print("L" + std::to_string(part.label) + ":\n");
                    continue;
                }
                std::string line = "  " + std::to_string(At()) + "\t" + kNames[static_cast<cell>(part.opcode)];
                code_.push_back(static_cast<cell>(part.opcode));
                for (const Operand& operand : part.operands)
                {
                    if (operand.label >= 0)
                        fixes_.push_back({code_.size(), operand.label});
                    code_.push_back(operand.value);
                    line += operand.label >= 0 ? " L" + std::to_string(operand.label) : " " + std::to_string(operand.value);
                }
                Print(line + "\n");
            }
        }

        void Link(const Program& program, std::vector<unsigned char>& image)
        {
            std::vector<unsigned char> names(2, 0);
            names[0] = 31;
            const auto addName = [&names](const std::string& name) {
                const std::size_t offset = names.size();
                names.insert(names.end(), name.begin(), name.end());
                names.push_back(0);
                return static_cast<uint32_t>(offset);
            };
            std::vector<AMX_FUNCSTUBNT> entries;
            for (std::size_t i = 0; i < program.publics.size(); ++i)
            {
                AMX_FUNCSTUBNT entry{};
                entry.address = static_cast<ucell>(labels_[program.functions[static_cast<std::size_t>(program.publics[i])].label]);
                entry.nameofs = addName("p" + std::to_string(i));
                entries.push_back(entry);
            }
            for (const char* name : kFuzzNativeNames)
            {
                AMX_FUNCSTUBNT entry{};
                entry.nameofs = addName(name);
                entries.push_back(entry);
            }
            while (names.size() % sizeof(cell) != 0)
                names.push_back(0);

            AMX_HEADER header{};
            header.magic = AMX_MAGIC;
            header.file_version = CUR_FILE_VERSION;
            header.amx_version = 10;
            header.defsize = sizeof(AMX_FUNCSTUBNT);
            header.cip = -1;
            const auto align = [](std::size_t size) { return static_cast<int32_t>((size + sizeof(cell) - 1) & ~(sizeof(cell) - 1)); };
            header.publics = align(sizeof(AMX_HEADER));
            header.natives = header.publics + static_cast<int32_t>(program.publics.size() * sizeof(AMX_FUNCSTUBNT));
            header.libraries = header.publics + static_cast<int32_t>(entries.size() * sizeof(AMX_FUNCSTUBNT));
            header.pubvars = header.tags = header.nametable = header.libraries;
            header.cod = header.nametable + static_cast<int32_t>(names.size());
            header.dat = header.cod + static_cast<int32_t>(code_.size() * sizeof(cell));
            header.hea = header.dat + static_cast<int32_t>(program.data.size() * sizeof(cell));
            header.stp = header.hea + kStackCells * static_cast<int32_t>(sizeof(cell));
            header.size = header.hea;
            for (AMX_FUNCSTUBNT& entry : entries)
                entry.nameofs += static_cast<uint32_t>(header.nametable);

            image.assign(static_cast<std::size_t>(header.size), 0);
            std::memcpy(image.data(), &header, sizeof(header));
            std::memcpy(image.data() + header.publics, entries.data(), entries.size() * sizeof(entries[0]));
            std::memcpy(image.data() + header.nametable, names.data(), names.size());
            std::memcpy(image.data() + header.cod, code_.data(), code_.size() * sizeof(cell));
            std::memcpy(image.data() + header.dat, program.data.data(), program.data.size() * sizeof(cell));
        }

        std::vector<cell> code_;
        std::map<int, cell> labels_;
        std::vector<std::pair<std::size_t, int>> fixes_;
        std::string* listing_ = nullptr;
    };

    struct Outcome
    {
        bool ran = false;
        std::string difference;
        unsigned jitRuns = 0;
        unsigned vmFallbacks = 0;
        std::size_t events = 0;
        std::size_t errors = 0;
    };

    Outcome Try(const Program& program)
    {
        Outcome outcome;
        std::vector<unsigned char> image;
        Result reference;
        Result jit;
        if (!Assembler().Build(program, image, nullptr) || !RunImage(image, program.calls, Engine::Interpreter, reference) ||
            !RunImage(image, program.calls, Engine::Jit, jit))
        {
            return outcome;
        }
        outcome.ran = true;
        outcome.difference = Compare(reference, jit);
        outcome.jitRuns = jit.jitRuns;
        outcome.vmFallbacks = jit.vmFallbacks;
        outcome.events = reference.events.size();
        for (const std::string& call : reference.calls)
            outcome.errors += call.find("error 0 ") == std::string::npos;
        return outcome;
    }

    bool Fails(const Program& program)
    {
        const Outcome outcome = Try(program);
        return outcome.ran && !outcome.difference.empty();
    }

    /* single instructions, from the statements that would stay valid without them */
    bool ShrinkStatement(const Program& program, Statement& statement)
    {
        for (const Part& part : statement.parts)
        {
            const Opcode opcode = part.opcode;
            const bool plain = (opcode >= Opcode::LOAD_PRI && opcode <= Opcode::LREF_S_ALT) || (opcode >= Opcode::CONST_PRI && opcode <= Opcode::SREF_S_ALT) ||
                (opcode >= Opcode::MOVE_PRI && opcode <= Opcode::XCHG) || (opcode >= Opcode::SHL && opcode <= Opcode::SMUL) || (opcode >= Opcode::ADD && opcode <= Opcode::INC_S) ||
                (opcode >= Opcode::DEC_PRI && opcode <= Opcode::DEC_S) || opcode == Opcode::BOUNDS || opcode >= Opcode::LOAD_BOTH;
            if (part.opcode != Opcode::NONE && !plain)
                return false;
        }
        bool changed = false;
        for (std::size_t i = 0; i < statement.parts.size();)
        {
            const std::vector<Part> saved = statement.parts;
            statement.parts.erase(statement.parts.begin() + static_cast<std::ptrdiff_t>(i));
            if (saved[i].opcode != Opcode::NONE && Fails(program))
            {
                changed = true;
                continue;
            }
            statement.parts = saved;
            ++i;
        }
        return changed;
    }

    /* removes what the failure does not need. blocks are shared with nothing else */
    bool ShrinkBlock(const Program& program, Block& block)
    {
        bool changed = false;
        for (std::size_t size = std::max<std::size_t>(block.size() / 2, 1); size > 0; size /= 2)
        {
            for (std::size_t at = 0; at + size <= block.size();)
            {
                const Block saved = block;
                block.erase(block.begin() + static_cast<std::ptrdiff_t>(at), block.begin() + static_cast<std::ptrdiff_t>(at + size));
                if (Fails(program))
                {
                    changed = true;
                    continue;
                }
                block = saved;
                at += size;
            }
        }
        for (std::size_t i = 0; i < block.size(); ++i)
        {
            for (const Part& part : block[i]->parts)
            {
                if (part.block != nullptr)
                    changed |= ShrinkBlock(program, *part.block);
            }
            changed |= ShrinkStatement(program, *block[i]);
        }
        return changed;
    }

    void Shrink(Program& program)
    {
        for (std::size_t i = 0; i < program.calls.size();)
        {
            const std::vector<Call> saved = program.calls;
            program.calls.erase(program.calls.begin() + static_cast<std::ptrdiff_t>(i));
            if (program.calls.empty() || !Fails(program))
            {
                program.calls = saved;
                ++i;
            }
        }
        for (int round = 0; round < 6; ++round)
        {
            bool changed = false;
            for (Function& function : program.functions)
                changed |= ShrinkBlock(program, function.body);
            if (!changed)
                break;
        }
    }
}

int Fuzz(uint32_t firstSeed, uint32_t count, bool keepGoing)
{
    uint64_t jitRuns = 0;
    uint64_t vmFallbacks = 0;
    uint64_t events = 0;
    uint64_t errors = 0;
    uint32_t failures = 0;
    uint32_t notRun = 0;
    for (uint32_t i = 0; i < count; ++i)
    {
        const uint32_t seed = firstSeed + i;
        g_currentSeed = seed;
        Program program = Generator(seed).Make();
        const Outcome outcome = Try(program);
        jitRuns += outcome.jitRuns;
        vmFallbacks += outcome.vmFallbacks;
        events += outcome.events;
        errors += outcome.errors;
        notRun += !outcome.ran;
        if (outcome.difference.empty())
            continue;

        ++failures;
        Shrink(program);
        std::string listing;
        std::vector<unsigned char> image;
        Assembler().Build(program, image, &listing);
        std::printf("FAIL seed %u: %s\n", seed, Try(program).difference.c_str());
        for (const Call& call : program.calls)
            std::printf("call p%d(%d, %d, &%d)\n", call.index, call.params[0], call.params[1], call.params[2]);
        std::printf("publics:");
        for (int index : program.publics)
            std::printf(" function %d", index);
        std::printf("%s\n", listing.c_str());
        std::fflush(stdout);
        if (!keepGoing)
            break;
    }
    std::printf("%u programs, %u differ, %u did not run | calls: %llu in the jit, %llu left to the vm, %llu with an error | %llu native calls\n", count, failures,
        notRun, static_cast<unsigned long long>(jitRuns), static_cast<unsigned long long>(vmFallbacks), static_cast<unsigned long long>(errors),
        static_cast<unsigned long long>(events));
    return failures == 0 && notRun == 0 && jitRuns != 0 ? 0 : 1;
}
