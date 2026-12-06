#pragma once

#include <rex/ppc.h>

void FreezeRagingBarbariansForGame();
void ApplyRagingBarbariansFecundity(PPCRegister& fecundity, PPCRegister& cityBase, PPCRegister& cityOffset);
void ApplyRagingBarbariansAggression(PPCRegister& aggression, PPCRegister& cityOrdinal);
