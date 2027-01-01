#ifndef TOYC_ADVANCED_OPT_H
#define TOYC_ADVANCED_OPT_H
#include "ir.h"
namespace toyir {
bool inlineFunctions(ModuleIR& module);
bool optimizeAdvanced(FunctionIR& fn);
void turnTailCallsIntoLoop(FunctionIR& fn);
void optimizeCountedLoops(FunctionIR& fn);
void layoutBlocks(FunctionIR& fn);
}
#endif
