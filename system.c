//------------------------------------------------------------------------
// SYSTEM : System specific code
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

#include "system.h"
#include "util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <ctype.h>
#include <math.h>
#include <limits.h>
#include <assert.h>
#include <pthread.h>
#if !defined(_WIN32)
#include <unistd.h>
#endif


#define DEBUG_ENABLED   0

#define DEBUGGING_FILE  "gb_debug.txt"

#define DEBUG_ENDIAN  0

static int cpu_big_endian = 0;


#define SYS_MSG_BUFLEN  4000

static char message_buf[SYS_MSG_BUFLEN];

#if DEBUG_ENABLED
static FILE *debug_fp = NULL;
#endif


//
// FatalError
//
void FatalError(const char *str, ...)
{
  va_list args;

  va_start(args, str);
  _vsnprintf(message_buf, sizeof(message_buf), str, args);
  va_end(args);

  TextFatalError("\nError: *** %s ***\n\n", message_buf);
}

//
// InternalError
//
void InternalError(const char *str, ...)
{
  va_list args;

  va_start(args, str);
  _vsnprintf(message_buf, sizeof(message_buf), str, args);
  va_end(args);

  TextFatalError("\nINTERNAL ERROR: *** %s ***\n\n", message_buf);
}

// A trial log holds formatted messages from a single candidate build.
// Keep the kind as well as the message, so replay preserves verboseness,
// warning totals and the diagnostic order of a normal build.
typedef enum
{
  MSG_NORMAL, MSG_VERBOSE, MSG_WARNING, MSG_MINOR
} message_kind_t;

struct trial_log_s
{
  char *data;
  size_t length, capacity;
};

static trial_log_t *trial_log;

void BeginTrialLog(void)
{
  assert(!trial_log);
  trial_log = UtilCalloc(sizeof(*trial_log));
}

trial_log_t *EndTrialLog(void)
{
  trial_log_t *log = trial_log;
  trial_log = NULL;
  return log;
}

static void OutputMessage(message_kind_t kind, const char *msg)
{
  switch (kind)
  {
    case MSG_NORMAL:
      TextPrintMsg("%s", msg);
#if DEBUG_ENABLED
      PrintDebug(">>> %s", msg);
#endif
      break;
    case MSG_VERBOSE:
      if (!cur_info->quiet)
        TextPrintMsg("%s", msg);
#if DEBUG_ENABLED
      PrintDebug(">>> %s", msg);
#endif
      break;
    case MSG_WARNING:
      TextPrintMsg("Warning: %s", msg);
      cur_state->total_big_warn++;
#if DEBUG_ENABLED
      PrintDebug("Warning: %s", msg);
#endif
      break;
    case MSG_MINOR:
      if (cur_info->mini_warnings)
        TextPrintMsg("Warning: %s", msg);
      cur_state->total_small_warn++;
#if DEBUG_ENABLED
      PrintDebug("MiniWarn: %s", msg);
#endif
      break;
  }
}

void FinishTrialLog(trial_log_t *log, int replay)
{
  size_t pos = 0;

  if (!log)
    return;

  if (replay)
  {
    while (pos < log->length)
    {
      message_kind_t kind = (message_kind_t) log->data[pos++];
      const char *msg = log->data + pos;
      OutputMessage(kind, msg);
      pos += strlen(msg) + 1;
    }
  }
  free(log->data);
  UtilFree(log);
}

static void EmitMessage(message_kind_t kind, const char *str, va_list args)
{
  _vsnprintf(message_buf, sizeof(message_buf), str, args);
  message_buf[sizeof(message_buf) - 1] = 0;

  if (trial_log)
  {
    size_t len = strlen(message_buf) + 1;
    size_t need = trial_log->length + 1 + len;
    if (need > trial_log->capacity)
    {
      size_t cap = trial_log->capacity ? trial_log->capacity * 2 : 4096;
      if (cap < need)
        cap = need;
      if (cap > INT_MAX)
        FatalError("Trial diagnostics are too large");
      trial_log->data = UtilRealloc(trial_log->data, (int) cap);
      trial_log->capacity = cap;
    }
    trial_log->data[trial_log->length++] = (char) kind;
    memcpy(trial_log->data + trial_log->length, message_buf, len);
    trial_log->length += len;
  }
  else
    OutputMessage(kind, message_buf);
}

void PrintMsg(const char *str, ...)
{
  va_list args;
  va_start(args, str);
  EmitMessage(MSG_NORMAL, str, args);
  va_end(args);
}

void PrintVerbose(const char *str, ...)
{
  va_list args;
  va_start(args, str);
  EmitMessage(MSG_VERBOSE, str, args);
  va_end(args);
}

void PrintWarn(const char *str, ...)
{
  va_list args;
  va_start(args, str);
  EmitMessage(MSG_WARNING, str, args);
  va_end(args);
}

void PrintMiniWarn(const char *str, ...)
{
  va_list args;
  va_start(args, str);
  EmitMessage(MSG_MINOR, str, args);
  va_end(args);
}

//
// SetErrorMsg
//
void SetErrorMsg(const char *str, ...)
{
  va_list args;

  va_start(args, str);
  _vsnprintf(message_buf, sizeof(message_buf), str, args);
  va_end(args);

  free(cur_state->message);

  cur_state->message = UtilStrDup(message_buf);
}


/* -------- debugging code ----------------------------- */

//
// InitDebug
//
void InitDebug(void)
{
#if DEBUG_ENABLED
  debug_fp = fopen(DEBUGGING_FILE, "w");

  if (! debug_fp)
    PrintWarn("Unable to open DEBUG FILE: %s\n", DEBUGGING_FILE);

  PrintDebug("=== START OF DEBUG FILE ===\n");
#endif
}

//
// TermDebug
//
void TermDebug(void)
{
#if DEBUG_ENABLED
  if (debug_fp)
  {
    PrintDebug("=== END OF DEBUG FILE ===\n");

    fclose(debug_fp);
    debug_fp = NULL;
  }
#endif
}

//
// PrintDebug
//
void PrintDebug(const char *str, ...)
{
#if DEBUG_ENABLED
  if (debug_fp)
  {
    va_list args;

    va_start(args, str);
    vfprintf(debug_fp, str, args);
    va_end(args);

    fflush(debug_fp);
  }
#else
  (void) str;
#endif
}


/* -------- endian code ----------------------------- */

//
// InitEndian
//
// Parts inspired by the Yadex endian.cc code.
//
void InitEndian(void)
{
  volatile union
  {
    uint8_g mem[32];
    uint32_g val;
  }
  u;
 
  /* sanity-check type sizes */

  if (sizeof(uint8_g) != 1)
    FatalError("Sanity check failed: sizeof(uint8_g) = %d", 
        (int)sizeof(uint8_g));

  if (sizeof(uint16_g) != 2)
    FatalError("Sanity check failed: sizeof(uint16_g) = %d", 
        (int)sizeof(uint16_g));

  if (sizeof(uint32_g) != 4)
    FatalError("Sanity check failed: sizeof(uint32_g) = %d", 
        (int)sizeof(uint32_g));

  /* check endianness */

  memset((uint32_g *) u.mem, 0, sizeof(u.mem));

  u.mem[0] = 0x70;  u.mem[1] = 0x71;
  u.mem[2] = 0x72;  u.mem[3] = 0x73;

# if DEBUG_ENDIAN
  PrintDebug("Endianness magic value: 0x%08x\n", u.val);
# endif

  if (u.val == 0x70717273)
    cpu_big_endian = 1;
  else if (u.val == 0x73727170)
    cpu_big_endian = 0;
  else
    FatalError("Sanity check failed: weird endianness (0x%08x)", u.val);

# if DEBUG_ENDIAN
  PrintDebug("Endianness = %s\n", cpu_big_endian ? "BIG" : "LITTLE");

  PrintDebug("Endianness check: 0x1234 --> 0x%04x\n", 
      (int) Endian_U16(0x1234));
  
  PrintDebug("Endianness check: 0x11223344 --> 0x%08x\n", 
      Endian_U32(0x11223344));
# endif
}

//
// Endian_U16
//
uint16_g Endian_U16(uint16_g x)
{
  if (cpu_big_endian)
    return (x >> 8) | (x << 8);
  else
    return x;
}

//
// Endian_U32
//
uint32_g Endian_U32(uint32_g x)
{
  if (cpu_big_endian)
    return (x >> 24) | ((x >> 8) & 0xff00) |
           ((x << 8) & 0xff0000) | (x << 24);
  else
    return x;
}


#define MAX_THREADS 64

static int DefaultThreads(void)
{
  const char *env;
  int n = 0;

  env = getenv("BSP64_THREADS");
  if (env) n = atoi(env);

  if (n <= 0)
  {
#if defined(_WIN32)
    env = getenv("NUMBER_OF_PROCESSORS");
    if (env) n = atoi(env);
#elif defined(_SC_NPROCESSORS_ONLN)
    n = (int) sysconf(_SC_NPROCESSORS_ONLN);
#endif
  }

  if (n < 1) n = 1;
  if (n > MAX_THREADS) n = MAX_THREADS;

  return n;
}

// The calling thread also drains the queue. If thread creation fails, existing
// workers still drain the shared queue.
void RunWorkers(void *(*worker)(void *), void *arg, int jobs)
{
  pthread_t threads[MAX_THREADS];
  int t, started = 0, count = DefaultThreads();

  if (count > jobs) count = jobs;
  for (t = 1; t < count; t++)
  {
    if (pthread_create(&threads[started], NULL, worker,
                       arg) != 0)
      break;
    started++;
  }

  worker(arg);
  for (t = 0; t < started; t++)
    pthread_join(threads[t], NULL);
}
