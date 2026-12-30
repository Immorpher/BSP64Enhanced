//------------------------------------------------------------------------
// SYSTEM : Bridging code
//------------------------------------------------------------------------
//
//  GL-Friendly Node Builder (C) 2000-2007 Andrew Apted
//
//  Based on 'BSP 2.3' by Colin Reed, Lee Killough and others.
//
//  This program is free software; you can redistribute it and/or
//  modify it under the terms of the GNU General Public License
//  as published by the Free Software Foundation; either version 2
//  of the License, or (at your option) any later version.
//
//  This program is distributed in the hope that it will be useful,
//  but WITHOUT ANY WARRANTY; without even the implied warranty of
//  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
//  GNU General Public License for more details.
//
//------------------------------------------------------------------------

#ifndef BSP64_SYSTEM_H
#define BSP64_SYSTEM_H

#include "builder.h"
#include "display.h"


// use this for inlining.  Usually defined in the makefile.
#ifndef INLINE_G
#define INLINE_G  /* nothing */
#endif

#ifndef _MSC_VER
#define _vsnprintf vsnprintf
#endif

// internal storage of node building parameters

extern const build_options_t *cur_info;
extern build_state_t *cur_state;


/* ----- function prototypes ---------------------------- */

// Launch bounded workers for a shared queue.
void RunWorkers(void *(*worker)(void *), void *arg, int jobs);

// fatal error messages (these don't return)
void FatalError(const char *str, ...) GCCATTR((format (printf, 1, 2), noreturn));
void InternalError(const char *str, ...) GCCATTR((format (printf, 1, 2), noreturn));

// display normal messages & warnings to the screen
// Keep a trial's diagnostics private until it is selected for output.
typedef struct trial_log_s trial_log_t;
void BeginTrialLog(void);
trial_log_t *EndTrialLog(void);
void FinishTrialLog(trial_log_t *log, int replay);

void PrintMsg(const char *str, ...) GCCATTR((format (printf, 1, 2)));
void PrintVerbose(const char *str, ...) GCCATTR((format (printf, 1, 2)));
void PrintWarn(const char *str, ...) GCCATTR((format (printf, 1, 2)));
void PrintMiniWarn(const char *str, ...) GCCATTR((format (printf, 1, 2)));

// set message for certain errors
void SetErrorMsg(const char *str, ...) GCCATTR((format (printf, 1, 2)));

// endian handling
void InitEndian(void);
uint16_g Endian_U16(uint16_g);
uint32_g Endian_U32(uint32_g);

// these are only used for debugging
void InitDebug(void);
void TermDebug(void);
void PrintDebug(const char *str, ...) GCCATTR((format (printf, 1, 2)));

#endif /* BSP64_SYSTEM_H */
