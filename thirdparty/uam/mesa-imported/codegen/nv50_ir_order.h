// re:Blue: instruction order and dependency barriers for Maxwell (PATCHES.md, re:Blue patches).
//
// Copyright (c) 2026 re:Blue contributors. BSD 3-Clause License, see LICENSE in the project root.
#pragma once

#include <cstdint>
#include <vector>

namespace nv50_ir {

class BasicBlock;
class Instruction;
class Program;
class TargetGM107;

// The six scoreboards ("barriers") of a warp, handed out over one block.
struct BarrierPlan
{
   struct Entry
   {
      int8_t wr = -1;   // set when the results are written, -1 none
      int8_t rd = -1;   // set when the sources have been read, -1 none
      uint8_t wait = 0; // barriers waited for before the instruction issues
   };
   std::vector<Entry> entries;
   int clocks = 0; // one warp's estimated clocks for the block, its last results included
};

// The barriers for these instructions, in this order (all of one block).
void planBarriers(const TargetGM107 *, const std::vector<Instruction *> &, BarrierPlan &);

// The estimated clocks of every block planned, summed (one warp, each block once): for choosing between two
// compiles of one shader.
extern long g_planClocks;

// After register allocation: every straight stretch in the order whose estimated clocks are least.
bool orderInstructions(Program *);

#ifdef REBLUE_ORDER_CHECK
void orderCheckBlock(const TargetGM107 *, BasicBlock *); // after the scheduling words are set
void orderCheckBefore(Program *);
struct OrderCheckTotals { long blocks, moved, clocks, errors; };
extern OrderCheckTotals g_orderCheck;
#endif

} // namespace nv50_ir
