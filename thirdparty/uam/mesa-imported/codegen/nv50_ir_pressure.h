// re:Blue: instruction order for fewer registers (PATCHES.md, re:Blue patches).
//
// Copyright (c) 2026 re:Blue contributors. BSD 3-Clause License, see LICENSE in the project root.
#pragma once

namespace nv50_ir {

class Program;

// Before register allocation, in SSA form: the blocks with more than 'enough' general registers alive at once in an
// order that needs fewer. False when nothing changed.
bool lowerPressure(Program *, int enough);

// The limit nv50_ir_generate_code passes, 0 for none (nv50_ir_set_pressure_limit).
extern int g_pressureLimit;

} // namespace nv50_ir
