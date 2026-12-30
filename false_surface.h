#ifndef BSP64_FALSE_SURFACE_H
#define BSP64_FALSE_SURFACE_H
#include "builder.h"
build_result_t FalseSurfaceCheck(void);
build_result_t FalseSurfaceBuild(void);
void FalseSurfaceClearRecovery(void);
int EnhancedBlind(int sector);
int EnhancedDonorOnly(int sector);
int EnhancedNoBlockmap(int line);
int EnhancedMergeSides(int line);
int EnhancedNoBsp(int line);
int EnhancedNoFlats(int sector);
#endif
