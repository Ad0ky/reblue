// re:Blue: instruction order for fewer registers, before register allocation (PATCHES.md, re:Blue patches).
//
// Copyright (c) 2026 re:Blue contributors. BSD 3-Clause License, see LICENSE in the project root.
//
// A shader's registers decide how many of its warps a Maxwell SM keeps at once (its register file is shared out in
// groups of eight registers a thread), and so how much of a texture fetch's wait other warps can fill. The order the
// source comes in is often a poor one for that: the lit pixel shaders fetch all of the shadow map's footprints first
// and add them up at the end.
//
// lowerPressure() takes the blocks that need more registers at once than the limit and schedules each of them bottom up:
// the source's order as long as that stays within the limit, else, of the instructions whose users are all placed, the
// one that leaves the fewest registers alive above it. Fewer registers than needed for the next group would only cost
// waits: fetches that overlapped would come one after another. So the caller (CompileBest) tries a few limits. The program is in SSA form then: an instruction may
// stand anywhere between what it reads and what reads it. What has effects, fixed registers, or condition flags keeps
// its order among its kind.
#include "codegen/nv50_ir.h"
#include "codegen/nv50_ir_order.h"
#include "codegen/nv50_ir_pressure.h"
#include "codegen/nv50_ir_target.h"

#include <algorithm>
#include <map>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace nv50_ir {

#ifdef REBLUE_ORDER_CHECK
long g_pressureChecked = 0;
#endif

namespace {

typedef std::unordered_set<Value *> Live;

int registers(Value *v)
{
   return v && v->asLValue() && v->reg.file == FILE_GPR ? (v->reg.size + 3) / 4 : 0;
}

int predicates(Value *v)
{
   return v && v->asLValue() && v->reg.file == FILE_PREDICATE ? 1 : 0;
}

bool tracked(Value *v)
{
   return registers(v) || predicates(v);
}

int count(const Live &live, int (*size)(Value *))
{
   int n = 0;
   for (Value *v : live)
      n += size(v);
   return n;
}

void stepUp(Instruction *i, Live &live)
{
   for (int d = 0; i->defExists(d); ++d)
      live.erase(i->getDef(d));
   for (int s = 0; i->srcExists(s); ++s)
      if (tracked(i->getSrc(s)))
         live.insert(i->getSrc(s));
}

struct Liveness
{
   std::vector<BasicBlock *> blocks;
   std::unordered_map<BasicBlock *, Live> out;
};

void liveness(Function *fn, Liveness &l)
{
   std::unordered_map<BasicBlock *, Live> in;
   IteratorRef it = fn->cfg.iteratorCFG();
   for (; !it->end(); it->next())
      l.blocks.push_back(BasicBlock::get(reinterpret_cast<Graph::Node *>(it->get())));
   for (bool changed = true; changed;) {
      changed = false;
      for (auto b = l.blocks.rbegin(); b != l.blocks.rend(); ++b) {
         Live live;
         for (Graph::EdgeIterator e = (*b)->cfg.outgoing(); !e.end(); e.next()) {
            BasicBlock *to = BasicBlock::get(e.getNode());
            live.insert(in[to].begin(), in[to].end());
            int from = 0;
            for (Graph::EdgeIterator q = to->cfg.incident(); !q.end(); q.next(), ++from) {
               if (BasicBlock::get(q.getNode()) != *b)
                  continue;
               for (Instruction *phi = to->getPhi(); phi && phi->op == OP_PHI; phi = phi->next)
                  if (phi->srcExists(from) && tracked(phi->getSrc(from)))
                     live.insert(phi->getSrc(from));
            }
         }
         l.out[*b] = live;
         for (Instruction *i = (*b)->getExit(); i; i = i->prev) {
            if (i->op == OP_PHI) {
               for (int d = 0; i->defExists(d); ++d)
                  live.erase(i->getDef(d));
            } else {
               stepUp(i, live);
            }
         }
         if (live != in[*b]) {
            in[*b].swap(live);
            changed = true;
         }
      }
   }
}

// The most registers alive at one instruction of the order, and the most predicates.
struct Need
{
   int gprs = 0, preds = 0;
};

Need need(const std::vector<Instruction *> &order, const Live &out)
{
   Live live = out;
   int gprs = count(live, registers), preds = count(live, predicates);
   Need n;
   n.gprs = gprs;
   n.preds = preds;
   for (size_t k = order.size(); k-- > 0;) {
      Instruction *i = order[k];
      for (int d = 0; i->defExists(d); ++d) {
         Value *v = i->getDef(d);
         if (live.erase(v)) {
            gprs -= registers(v);
            preds -= predicates(v);
         } else { // written and never read: a register all the same
            n.gprs = std::max(n.gprs, gprs + registers(v));
         }
      }
      for (int s = 0; i->srcExists(s); ++s) {
         Value *v = i->getSrc(s);
         if (tracked(v) && live.insert(v).second) {
            gprs += registers(v);
            preds += predicates(v);
         }
      }
      n.gprs = std::max(n.gprs, gprs);
      n.preds = std::max(n.preds, preds);
   }
   return n;
}

// Instructions that keep their order among themselves.
bool ordered(Instruction *i)
{
   if (i->fixed || i->terminator || i->asFlow() || i->join)
      return true;
   switch (i->op) {
   case OP_EXPORT:
   case OP_STORE:
   case OP_ATOM:
   case OP_CCTL:
   case OP_MEMBAR:
   case OP_BAR:
   case OP_EMIT:
   case OP_RESTART:
   case OP_DISCARD:
   case OP_PIXLD:
   case OP_QUADON:
   case OP_QUADPOP:
   case OP_WRSV:
   case OP_RDSV:
   case OP_VFETCH:
   case OP_PFETCH:
   case OP_AFETCH:
   case OP_NOP:
      return true;
   case OP_LOAD:
      return i->getSrc(0)->reg.file != FILE_MEMORY_CONST;
   default:
      break;
   }
   for (int d = 0; i->defExists(d); ++d)
      if (i->getDef(d)->reg.data.id >= 0 || i->getDef(d)->reg.file == FILE_FLAGS)
         return true;
   for (int s = 0; i->srcExists(s); ++s) {
      Value *v = i->getSrc(s);
      if (v->reg.file == FILE_FLAGS || (v->asLValue() && v->reg.data.id >= 0))
         return true;
   }
   return false;
}

// Bottom up. 'after' is what is alive after the block; the source's order is left only above 'limit'.
std::vector<Instruction *> schedule(const std::vector<Instruction *> &insns, const Live &after, int limit)
{
   const int count = int(insns.size());
   std::unordered_map<Value *, int> definedBy;
   std::vector<std::set<int>> above(count); // must stand before
   std::vector<int> below(count, 0);        // how many must stand after and are not placed
   int last = -1, wall = -1, kill = -1;
   std::vector<int> textures;
   for (int k = 0; k < count; ++k) {
      Instruction *i = insns[k];
      for (int s = 0; i->srcExists(s); ++s) {
         auto d = definedBy.find(i->getSrc(s));
         if (d != definedBy.end())
            above[k].insert(d->second);
      }
      for (int d = 0; i->defExists(d); ++d)
         definedBy[i->getDef(d)] = k;
      if (ordered(i)) {
         if (last >= 0)
            above[k].insert(last);
         last = k;
      }
      // Nothing passes control flow: where the threads come together again, where they part, the block's end.
      if (wall >= 0)
         above[k].insert(wall);
      if (i->asFlow() || i->terminator || i->join) {
         for (int q = 0; q < k; ++q)
            above[k].insert(q);
         wall = k;
      }
      // A texture's level comes from its neighbours: no fetch passes a pixel's end.
      if (i->asTex()) {
         if (kill >= 0)
            above[k].insert(kill);
         textures.push_back(k);
      } else if (i->op == OP_DISCARD) {
         above[k].insert(textures.begin(), textures.end());
         kill = k;
      }
   }
   for (int k = 0; k < count; ++k)
      for (int q : above[k])
         ++below[q];

   Live live = after;
   std::set<int> ready;
   for (int k = 0; k < count; ++k)
      if (!below[k])
         ready.insert(k);

   std::vector<Instruction *> order(count);
   int alive = nv50_ir::count(live, registers);
   for (int at = count; at-- > 0;) {
      int best = -1, bestChange = 0;
      for (auto r = ready.rbegin(); r != ready.rend(); ++r) {
         Instruction *i = insns[*r];
         int change = 0;
         for (int d = 0; i->defExists(d); ++d)
            if (live.count(i->getDef(d)))
               change -= registers(i->getDef(d));
         for (int s = 0; i->srcExists(s); ++s) {
            Value *v = i->getSrc(s);
            bool again = live.count(v) != 0;
            for (int p = 0; p < s && !again; ++p)
               again = i->getSrc(p) == v;
            if (!again)
               change += registers(v);
         }
         if (best < 0 || change < bestChange) { // else the later one in the source
            best = *r;
            bestChange = change;
         }
         if (r == ready.rbegin() && alive + change <= limit)
            break;
      }
      alive += bestChange;
      ready.erase(best);
      order[at] = insns[best];
      stepUp(insns[best], live);
      for (int q : above[best])
         if (!--below[q])
            ready.insert(q);
   }
   return order;
}

#ifdef REBLUE_ORDER_CHECK
// Apart from the scheduler's own graph: the same instructions, every value read after it is made, and the ones with
// effects, the control flow and the fetches around a pixel's end where they were.
void pressureCheck(const std::vector<Instruction *> &was, const std::vector<Instruction *> &now)
{
   long bad = 0;
   std::map<Instruction *, int> at;
   for (size_t k = 0; k < now.size(); ++k)
      at[now[k]] = int(k);
   bad += at.size() != was.size() || now.size() != was.size();
   std::map<Value *, Instruction *> made;
   for (Instruction *i : was) {
      if (!at.count(i)) {
         ++bad;
         continue;
      }
      for (int s = 0; i->srcExists(s); ++s)
         if (made.count(i->getSrc(s)))
            bad += at[made[i->getSrc(s)]] >= at[i];
      for (int d = 0; i->defExists(d); ++d)
         made[i->getDef(d)] = i;
   }
   for (size_t a = 0; a < was.size(); ++a)
      for (size_t b = a + 1; b < was.size(); ++b) {
         Instruction *x = was[a], *y = was[b];
         const bool flow = x->asFlow() || y->asFlow() || x->join || y->join || x->op == OP_JOIN || y->op == OP_JOIN;
         const bool effects = (x->fixed || x->op == OP_EXPORT || x->op == OP_STORE || x->op == OP_DISCARD) &&
                              (y->fixed || y->op == OP_EXPORT || y->op == OP_STORE || y->op == OP_DISCARD);
         const bool kill = (x->op == OP_DISCARD && y->asTex()) || (y->op == OP_DISCARD && x->asTex());
         if (flow || effects || kill)
            bad += at[x] >= at[y];
      }
   g_pressureChecked += 1;
   if (bad)
      g_orderCheck.errors += bad;
}
#endif

struct Candidate
{
   BasicBlock *block;
   std::vector<Instruction *> insns, order;
   Need was, now;
};

void tryOrder(Candidate &c, const Live &out, int limit)
{
   c.order = schedule(c.insns, out, limit);
   c.now = need(c.order, out);
   if (c.now.gprs >= c.was.gprs || c.now.preds > std::max(c.was.preds, 5)) {
      c.order.clear();
      c.now = c.was;
   }
}

} // namespace

int g_pressureLimit = 0;

bool lowerPressure(Program *prog, int enough)
{
   bool changed = false;
   for (ArrayList::Iterator f = prog->allFuncs.iterator(); !f.end(); f.next()) {
      Liveness l;
      liveness(reinterpret_cast<Function *>(f.get()), l);

      std::vector<Candidate> all;
      int floor = enough; // what the program needs whatever is done here
      for (BasicBlock *b : l.blocks) {
         Candidate c;
         c.block = b;
         for (Instruction *i = b->getEntry(); i; i = i->next)
            c.insns.push_back(i);
         c.was = c.now = need(c.insns, l.out[b]);
         if (c.was.gprs > enough && c.insns.size() > 2)
            tryOrder(c, l.out[b], 0);
         floor = std::max(floor, c.now.gprs);
         all.push_back(c);
      }
      for (Candidate &c : all) {
         if (c.was.gprs <= floor)
            continue;
         // As little out of the source's order as gives the floor.
         for (int limit = floor; limit > 0 && c.now.gprs <= floor; limit -= 2) {
            Candidate t = c;
            t.now = t.was;
            t.order.clear();
            tryOrder(t, l.out[c.block], limit);
            if (!t.order.empty() && t.now.gprs <= floor) {
               c = t;
               break;
            }
         }
         if (c.order.empty())
            continue;
#ifdef REBLUE_ORDER_CHECK
         pressureCheck(c.insns, c.order);
#endif
         for (Instruction *i : c.insns)
            c.block->remove(i);
         for (Instruction *i : c.order)
            c.block->insertTail(i);
         changed = true;
      }
   }
   return changed;
}

} // namespace nv50_ir

extern "C" void nv50_ir_set_pressure_limit(int limit) { nv50_ir::g_pressureLimit = limit; }
