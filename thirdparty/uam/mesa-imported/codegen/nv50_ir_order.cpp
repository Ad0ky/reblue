// re:Blue: instruction order and dependency barriers for Maxwell (PATCHES.md, re:Blue patches).
//
// Copyright (c) 2026 re:Blue contributors. BSD 3-Clause License, see LICENSE in the project root.
//
// uam emits instructions in the order the source had them and hands its six barriers to whoever comes first. Two things
// cost a warp clocks that way: a texture is fetched right before its first use, so nothing covers its latency; and an
// instruction whose sources nobody in the block overwrites keeps its read barrier to the block's end, so a long block
// soon has one barrier left, and whoever waits for it waits for everything on it.
//
// orderInstructions() is a list scheduler over each stretch between instructions that must stay where they are. It
// only permutes: no instruction, operand or register changes, so the results are the same bits. It tries a few sets of
// latencies, plans the barriers for each and keeps the order with the fewest estimated clocks, the original's among
// them. planBarriers() is also what the emitter then uses.
#include "codegen/nv50_ir.h"
#include "codegen/nv50_ir_target_gm107.h"
#include "codegen/nv50_ir_order.h"

#include <algorithm>
#include <climits>
#include <map>

namespace nv50_ir {

namespace {

// Registers as one flat space: 255 GPRs (255 is RZ), 7 predicates (7 is PT), the flags.
enum { RES_PRED = 256, RES_FLAGS = 264, RES_COUNT = 265 };

// The number is the representative's, as the emitter writes it; the size the value's own: a value that was allocated
// as a part of a vector has the whole vector as its representative.
template <typename F>
void forResources(const Value *own, F f)
{
   if (!own)
      return;
   const Value *v = own->rep();
   const int id = v->reg.data.id;
   if (v->reg.file == FILE_GPR) {
      const int n = std::max(1, own->reg.size / 4);
      for (int r = id; r < id + n; ++r)
         if (r >= 0 && r < 255)
            f(r);
   } else if (v->reg.file == FILE_PREDICATE) {
      if (id >= 0 && id < 7)
         f(RES_PRED + id);
   } else if (v->reg.file == FILE_FLAGS) {
      f(RES_FLAGS + 0);
   }
}

template <typename F>
void forReads(const Instruction *i, F f)
{
   for (int s = 0; i->srcExists(s); ++s)
      forResources(i->getSrc(s), f);
}

template <typename F>
void forWrites(const Instruction *i, F f)
{
   for (int d = 0; i->defExists(d); ++d)
      forResources(i->getDef(d), f);
}

struct Latencies
{
   int texture, load, attribute, special, convert, release;
};

// What the estimate counts with. The absolute numbers matter less than their order: other warps run in the waits.
const Latencies kEstimate = { 200, 50, 24, 20, 14, 10 };

// The latencies the scheduler plans with: how far apart it tries to put a result and its use.
const Latencies kPlans[] = {
   { 200, 50, 24, 20, 14, 10 },
   { 100, 50, 24, 20, 14, 10 },
   { 400, 100, 40, 30, 20, 10 },
   { 60, 30, 16, 14, 12, 6 },
   { 200, 50, 6, 20, 14, 10 },
   { 30, 16, 6, 8, 8, 4 },
};

int resultLatency(const TargetGM107 *targ, const Instruction *i, const Latencies &l, bool variable)
{
   if (!variable) {
      for (int d = 0; i->defExists(d); ++d)
         if (i->def(d).getFile() == FILE_PREDICATE)
            return 13; // SchedDataCalculatorGM107::recordWr
      return targ->getLatency(i);
   }
   switch (Target::getOpClass(i->op)) {
   case OPCLASS_TEXTURE:
   case OPCLASS_SURFACE:
      return l.texture;
   case OPCLASS_ATOMIC:
   case OPCLASS_LOAD:
   case OPCLASS_STORE:
      return i->op == OP_VFETCH ? l.attribute : l.load;
   case OPCLASS_SFU:
      return i->op == OP_LINTERP || i->op == OP_PINTERP ? l.attribute : l.special;
   default:
      return l.convert;
   }
}

// Instructions nothing moves across. Game shaders have few of them besides the flow at a block's end.
bool isFence(const Instruction *i)
{
   if (i->isPseudo() || i->asFlow() || i->join || i->terminator || i->exit)
      return true;
   switch (i->op) {
   case OP_MOV: // the common case first
   case OP_ADD:
   case OP_MUL:
   case OP_MAD:
      return false;
   case OP_STORE:
   case OP_ATOM:
   case OP_DISCARD:
   case OP_JOIN:
   case OP_EMIT:
   case OP_RESTART:
   case OP_BAR:
   case OP_MEMBAR:
   case OP_TEXBAR:
   case OP_QUADON:
   case OP_QUADPOP:
   case OP_CCTL:
   case OP_SUSTB:
   case OP_SUSTP:
   case OP_SUREDB:
   case OP_SUREDP:
      return true;
   default:
      return false;
   }
}

bool needsWriteBarrier(const TargetGM107 *targ, const Instruction *i)
{
   if (!targ->isBarrierRequired(i))
      return false;
   for (int d = 0; i->defExists(d); ++d) {
      const DataFile f = i->def(d).getFile();
      if (f == FILE_GPR || f == FILE_FLAGS || f == FILE_PREDICATE)
         return true;
   }
   return false;
}

// Sources that the results' own barrier does not cover already.
bool needsReadBarrier(const TargetGM107 *targ, const Instruction *i)
{
   if (!targ->isBarrierRequired(i))
      return false;
   bool own[RES_COUNT] = {};
   forWrites(i, [&](int r) { own[r] = true; });
   bool need = false;
   forReads(i, [&](int r) { need |= r < RES_PRED && !own[r]; });
   return need;
}

struct Node
{
   Instruction *insn;
   int latency;  // until its results can be read
   int release;  // until its sources may be overwritten
   std::vector<std::pair<int, int>> next; // node, clocks
   int preds = 0;
   int path = 0; // clocks from here to the stretch's end
   int avail = 0;
};

void addEdge(std::vector<Node> &n, int from, int to, int clocks)
{
   if (from == to)
      return;
   for (auto &e : n[from].next)
      if (e.first == to) {
         e.second = std::max(e.second, clocks);
         return;
      }
   n[from].next.emplace_back(to, clocks);
   ++n[to].preds;
}

// One stretch, in list order.
void orderStretch(const TargetGM107 *targ, std::vector<Instruction *> &insns, size_t begin, size_t end,
                  const Latencies &lat)
{
   const int count = int(end - begin);
   std::vector<Node> n(count);
   std::vector<int> lastWrite(RES_COUNT, -1);
   std::vector<std::vector<int>> readers(RES_COUNT);
   std::vector<int> exports, fetches;

   for (int k = 0; k < count; ++k) {
      Instruction *i = n[k].insn = insns[begin + k];
      const bool variable = targ->isBarrierRequired(i);
      n[k].latency = resultLatency(targ, i, lat, variable);
      n[k].release = variable ? lat.release : 1;

      forReads(i, [&](int r) {
         if (lastWrite[r] >= 0)
            addEdge(n, lastWrite[r], k, n[lastWrite[r]].latency);
      });
      forWrites(i, [&](int r) {
         if (lastWrite[r] >= 0)
            addEdge(n, lastWrite[r], k, n[lastWrite[r]].latency);
         for (int q : readers[r])
            addEdge(n, q, k, n[q].release);
      });
      forReads(i, [&](int r) { readers[r].push_back(k); });
      forWrites(i, [&](int r) {
         lastWrite[r] = k;
         readers[r].clear();
      });

      // A vertex shader's inputs and outputs are one memory: neither passes the other, and outputs keep their order.
      if (i->op == OP_EXPORT) {
         for (int q : fetches)
            addEdge(n, q, k, 1);
         if (!exports.empty())
            addEdge(n, exports.back(), k, 1);
         exports.push_back(k);
      } else if (i->op == OP_VFETCH || i->op == OP_PFETCH || i->op == OP_AFETCH) {
         if (!exports.empty())
            addEdge(n, exports.back(), k, 1);
         fetches.push_back(k);
      }
   }

   for (int k = count - 1; k >= 0; --k) {
      n[k].path = n[k].latency;
      for (auto &e : n[k].next)
         n[k].path = std::max(n[k].path, e.second + n[e.first].path);
   }

   std::vector<int> ready;
   for (int k = 0; k < count; ++k)
      if (!n[k].preds)
         ready.push_back(k);

   int clock = 0;
   for (int at = 0; at < count; ++at) {
      // The longest path among those that need not wait, else whoever waits least; the source's order decides ties.
      int best = -1;
      for (int k : ready) {
         if (best < 0) {
            best = k;
            continue;
         }
         const int wk = std::max(0, n[k].avail - clock), wb = std::max(0, n[best].avail - clock);
         if (wk != wb ? wk < wb : n[k].path != n[best].path ? n[k].path > n[best].path : k < best)
            best = k;
      }
      ready.erase(std::find(ready.begin(), ready.end(), best));
      clock = std::max(clock, n[best].avail);
      insns[begin + at] = n[best].insn;
      for (auto &e : n[best].next) {
         Node &t = n[e.first];
         t.avail = std::max(t.avail, clock + e.second);
         if (!--t.preds)
            ready.push_back(e.first);
      }
      ++clock;
   }
}

} // namespace

long g_planClocks = 0;

void planBarriers(const TargetGM107 *targ, const std::vector<Instruction *> &insns, BarrierPlan &plan)
{
   const int count = int(insns.size());
   const int never = count; // no use in this block: the next one waits for every barrier at its start
   plan.entries.assign(count, BarrierPlan::Entry());

   // The first later instruction that reads or writes a result; that writes a source.
   std::vector<int> firstUse(count, never), firstOverwrite(count, never);
   {
      std::vector<int> nextRead(RES_COUNT, never), nextWrite(RES_COUNT, never);
      for (int k = count - 1; k >= 0; --k) {
         forWrites(insns[k], [&](int r) {
            firstUse[k] = std::min(firstUse[k], std::min(nextRead[r], nextWrite[r]));
         });
         forReads(insns[k], [&](int r) { firstOverwrite[k] = std::min(firstOverwrite[k], nextWrite[r]); });
         forWrites(insns[k], [&](int r) {
            nextWrite[r] = k;
            nextRead[r] = never;
         });
         forReads(insns[k], [&](int r) { nextRead[r] = k; });
      }
   }

   struct Barrier
   {
      int members = 0;
      int need = 0; // the first instruction that waits for it
      int done = 0; // when the last of its members is through
   } bar[6];
   std::vector<int> ready(RES_COUNT, 0); // results of a fixed latency
   int clock = 0;

   for (int k = 0; k < count; ++k) {
      Instruction *i = insns[k];
      BarrierPlan::Entry &e = plan.entries[k];

      for (int b = 0; b < 6; ++b)
         if (bar[b].members && (bar[b].need <= k || i->op == OP_EXIT)) {
            e.wait |= 1 << b;
            clock = std::max(clock, bar[b].done);
            bar[b] = Barrier();
         }
      forReads(i, [&](int r) { clock = std::max(clock, ready[r]); });

      const bool variable = targ->isBarrierRequired(i);
      const int latency = resultLatency(targ, i, kEstimate, variable);
      if (!variable)
         forWrites(i, [&](int r) { ready[r] = clock + latency; });

      auto take = [&](int need, int done, int other) {
         // Nobody loses by a barrier that is waited for at the same instruction.
         int best = -1;
         for (int b = 0; b < 6 && best < 0; ++b)
            if (b != other && bar[b].members && bar[b].members < 32 && bar[b].need == need)
               best = b;
         for (int b = 0; b < 6 && best < 0; ++b)
            if (b != other && !bar[b].members)
               best = b;
         if (best < 0) {
            // Shared: the earlier of the two waits then waits for both. Estimated at a clock an instruction.
            int cost = INT_MAX;
            for (int b = 0; b < 6; ++b) {
               if (b == other)
                  continue;
               const int at = clock + (std::min(need, bar[b].need) - k);
               const int early = need < bar[b].need ? bar[b].done : done;
               const int c = std::max(0, early - at) + (bar[b].members >= 32 ? 1 << 20 : 0);
               if (c < cost) {
                  cost = c;
                  best = b;
               }
            }
         }
         Barrier &b = bar[best];
         b.need = b.members ? std::min(b.need, need) : need;
         b.done = std::max(b.done, done);
         ++b.members;
         return best;
      };

      if (needsWriteBarrier(targ, i))
         e.wr = take(firstUse[k], clock + latency, -1);
      if (needsReadBarrier(targ, i) && !(e.wr >= 0 && firstUse[k] < never && firstUse[k] <= firstOverwrite[k]))
         e.rd = take(firstOverwrite[k], clock + kEstimate.release, e.wr);
      ++clock;
   }

   for (int b = 0; b < 6; ++b)
      if (bar[b].members)
         clock = std::max(clock, bar[b].done);
   plan.clocks = clock;
}

#ifdef REBLUE_ORDER_CHECK
static std::map<const BasicBlock *, std::vector<Instruction *>> g_orderBefore;
#endif

namespace {

class InstructionOrder : public Pass
{
private:
   virtual bool visit(BasicBlock *bb)
   {
      const TargetGM107 *targ = static_cast<const TargetGM107 *>(prog->getTarget());
      std::vector<Instruction *> source;
      for (Instruction *i = bb->getEntry(); i; i = i->next)
         source.push_back(i);
      if (source.size() < 3)
         return true;

      BarrierPlan plan;
      planBarriers(targ, source, plan);
      int clocks = plan.clocks;
      std::vector<Instruction *> best;
      for (const Latencies &lat : kPlans) {
         std::vector<Instruction *> order = source;
         size_t begin = 0;
         for (size_t k = 0; k <= order.size(); ++k) {
            if (k < order.size() && !isFence(order[k]))
               continue;
            if (k - begin > 1)
               orderStretch(targ, order, begin, k, lat);
            begin = k + 1;
         }
         planBarriers(targ, order, plan);
         if (plan.clocks < clocks) {
            clocks = plan.clocks;
            best.swap(order);
         }
      }
      if (best.empty())
         return true;

      // Put them in place from the front; permuteAdjacent keeps the block's entry and exit right.
      Instruction *at = bb->getEntry();
      for (Instruction *want : best) {
         if (want == at) {
            at = at->next;
            continue;
         }
         while (want->next != at)
            bb->permuteAdjacent(want->prev, want);
      }
      return true;
   }
};

} // namespace

bool orderInstructions(Program *prog)
{
   InstructionOrder pass;
   return pass.run(prog, false, true);
}

#ifdef REBLUE_ORDER_CHECK
void orderCheckBefore(Program *prog)
{
   g_orderBefore.clear();
   for (ArrayList::Iterator fi = prog->allFuncs.iterator(); !fi.end(); fi.next()) {
      Function *fn = reinterpret_cast<Function *>(fi.get());
      for (IteratorRef it = fn->cfg.iteratorDFS(true); !it->end(); it->next()) {
         BasicBlock *bb = BasicBlock::get(reinterpret_cast<Graph::Node *>(it->get()));
         for (Instruction *i = bb->getEntry(); i; i = i->next)
            g_orderBefore[bb].push_back(i);
      }
   }
}

// Two checks that share nothing with the passes above but the register numbering. The values: both orders are run
// with a number for every distinct value, and each instruction must read, and each register must end with, the same.
// The timing: the finished scheduling words are followed as the hardware does, and no read or write may come before
// what it depends on.
OrderCheckTotals g_orderCheck;

static void runValues(const std::vector<Instruction *> &order, std::map<const Instruction *, std::vector<long>> &in,
                      std::vector<long> &regs)
{
   std::map<const Instruction *, int> number;
   regs.assign(RES_COUNT + 1, 0); // the last one: attribute memory
   for (int r = 0; r < RES_COUNT + 1; ++r)
      regs[r] = -1 - r;
   for (const Instruction *i : order) {
      std::vector<long> &v = in[i];
      forReads(i, [&](int r) { v.push_back(regs[r]); });
      if (i->op == OP_EXPORT || i->op == OP_VFETCH || i->op == OP_PFETCH || i->op == OP_AFETCH)
         v.push_back(regs[RES_COUNT]);
      if (i->predSrc >= 0) // not executed: the old value stays
         forWrites(i, [&](int r) { v.push_back(regs[r]); });
      int d = 0;
      forWrites(i, [&](int r) { regs[r] = (long(i->id) << 20) + (long(i->serial & 0xfff) << 8) + ++d; });
      if (i->op == OP_EXPORT)
         regs[RES_COUNT] = (long(i->id) << 20) + 0xff;
   }
}

void orderCheckBlock(const TargetGM107 *targ, BasicBlock *bb)
{
   auto it = g_orderBefore.find(bb);
   if (it == g_orderBefore.end())
      return;
   std::vector<Instruction *> after;
   for (Instruction *i = bb->getEntry(); i; i = i->next)
      after.push_back(i);
   // The emitter leaves out jumps to the next block.
   std::vector<Instruction *> before;
   for (Instruction *i : it->second)
      if (i->bb == bb || std::find(after.begin(), after.end(), i) != after.end())
         before.push_back(i);
   ++g_orderCheck.blocks;
   auto fail = [&](const char *what, int k) {
      ++g_orderCheck.errors;
      fprintf(stderr, "order check: %s, BB:%i instruction %i\n", what, bb->getId(), k);
      if (getenv("ORDER_CHECK_PRINT") && k >= 0)
         for (int q = std::max(0, k - 14); q <= k; ++q) {
            fprintf(stderr, "  %3i st %2i wr %i rd %i wait %02x ", q, after[q]->sched & 15, after[q]->sched >> 5 & 7,
                    after[q]->sched >> 8 & 7, after[q]->sched >> 11 & 63);
            fprintf(stderr, "op %d w", int(after[q]->op));
            forWrites(after[q], [&](int r) { fprintf(stderr, " %d", r); });
            fprintf(stderr, " r");
            forReads(after[q], [&](int r) { fprintf(stderr, " %d", r); });
            fprintf(stderr, "\n");
         }
   };
   if (before.size() != after.size() ||
       !std::is_permutation(before.begin(), before.end(), after.begin()))
      return fail("not a permutation", -1);
   g_orderCheck.moved += before != after;

   std::map<const Instruction *, std::vector<long>> inBefore, inAfter;
   std::vector<long> endBefore, endAfter;
   int id = 0;
   std::map<const Instruction *, int> ids;
   for (Instruction *i : before)
      ids[i] = i->id, i->id = ++id;
   runValues(before, inBefore, endBefore);
   runValues(after, inAfter, endAfter);
   for (Instruction *i : before)
      i->id = ids[i];
   for (size_t k = 0; k < after.size(); ++k)
      if (inBefore[after[k]] != inAfter[after[k]])
         fail("reads another value", int(k));
   if (endBefore != endAfter)
      fail("a register ends with another value", -1);
   // What must not move at all.
   std::vector<Instruction *> fb, fa;
   for (Instruction *i : before)
      if (isFence(i) || i->op == OP_EXPORT)
         fb.push_back(i);
   for (Instruction *i : after)
      if (isFence(i) || i->op == OP_EXPORT)
         fa.push_back(i);
   if (fb != fa)
      fail("a fixed instruction moved", -1);

   struct Pending { int writer = -1; std::vector<int> readers; };
   for (int k = 0; k < int(after.size()); ++k)
      for (int d = 0; after[k]->defExists(d); ++d)
         if (after[k]->getDef(d)->reg.data.id != after[k]->def(d).rep()->reg.data.id)
            fail("a value and its representative have other registers", k);
   std::vector<Pending> res(RES_COUNT);
   std::vector<int> issue(after.size()), wrDone(after.size(), 0), rdDone(after.size(), 0);
   int clock = 0, wall = 0, doneAt[6] = {}; // wall: with the waits
   for (int k = 0; k < int(after.size()); ++k) {
      const Instruction *i = after[k];
      const int wt = i->sched >> 11 & 0x3f;
      for (int b = 0; b < 6; ++b)
         if (wt >> b & 1)
            wall = std::max(wall, doneAt[b]);
      issue[k] = clock;
      {
         const int wr = i->sched >> 5 & 7, rd = i->sched >> 8 & 7;
         if (wr < 6)
            doneAt[wr] = std::max(doneAt[wr], wall + resultLatency(targ, i, kEstimate, true));
         if (rd < 6)
            doneAt[rd] = std::max(doneAt[rd], wall + kEstimate.release);
      }
      wall += i->sched & 15;
      for (int q = 0; q < k; ++q) {
         const int wr = after[q]->sched >> 5 & 7, rd = after[q]->sched >> 8 & 7;
         if (wr < 6 && (wt >> wr & 1)) {
            if (clock - issue[q] < 2)
               fail("waits for a barrier that is not active yet", k);
            wrDone[q] = 1;
         }
         if (rd < 6 && (wt >> rd & 1)) {
            if (clock - issue[q] < 2)
               fail("waits for a barrier that is not active yet", k);
            rdDone[q] = 1;
         }
      }
      auto needResult = [&](int r) {
         const int w = res[r].writer;
         if (w < 0)
            return;
         if (targ->isBarrierRequired(after[w])) {
            if (!wrDone[w])
               fail("a result is used before its barrier", k);
         } else if (clock - issue[w] < (r >= RES_PRED && r < RES_FLAGS ? 13 : targ->getLatency(after[w])))
            fail("a result is used too early", k);
      };
      forReads(i, needResult);
      forWrites(i, [&](int r) {
         const int w = res[r].writer;
         if (w >= 0 && targ->isBarrierRequired(after[w]) && !wrDone[w])
            fail("a result is overwritten before it is written", k);
         for (int q : res[r].readers)
            if (q != k && targ->isBarrierRequired(after[q]) && !rdDone[q] && !wrDone[q])
               fail("a source is overwritten before it is read", k);
      });
      forReads(i, [&](int r) { res[r].readers.push_back(k); });
      forWrites(i, [&](int r) {
         res[r].writer = k;
         res[r].readers.clear();
      });
      clock += i->sched & 15;
   }
   for (int d : doneAt)
      wall = std::max(wall, d);
   g_orderCheck.clocks += wall;
}
#endif

} // namespace nv50_ir

extern "C" long nv50_ir_take_plan_clocks(void)
{
   const long clocks = nv50_ir::g_planClocks;
   nv50_ir::g_planClocks = 0;
   return clocks;
}
