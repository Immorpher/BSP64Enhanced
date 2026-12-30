//------------------------------------------------------------------------
// DISPLAY : Command-line display routines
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

#include "builder.h"

#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>

#ifdef UNIX
#include <unistd.h>
#endif

#include "display.h"

static boolean_g disable_progress = FALSE;
static boolean_g progress_active = FALSE;
static int progress_target;
static int progress_shown;

void TextStartup(void)
{
  setbuf(stdout, NULL);

#ifdef UNIX
  // No progress animation if stderr is redirected.
  if (!isatty(2))
    disable_progress = TRUE;
#endif
}

void TextDisableProgress(void)
{
  disable_progress = TRUE;
}

void TextPrintMsg(const char *str, ...)
{
  va_list args;
  va_start(args, str);
  vprintf(str, args);
  va_end(args);
  fflush(stdout);
}

void TextFatalError(const char *str, ...)
{
  va_list args;
  va_start(args, str);
  vfprintf(stderr, str, args);
  va_end(args);
  exit(5);
}

static void ClearProgress(void)
{
  fprintf(stderr, "                \b\b\b\b\b\b\b\b\b\b\b\b\b\b\b\b");
}

void ProgressStart(int limit)
{
  progress_active = TRUE;
  progress_target = limit;
  progress_shown = -1;
  ProgressSet(0);
}

void ProgressSet(int count)
{
  int perc;
  if (!progress_active || disable_progress || progress_target <= 0)
    return;

  if (count > progress_target)
    TextFatalError("\nINTERNAL ERROR: Progress went past target !\n\n");

  perc = count * 100 / progress_target;
  if (perc == progress_shown)
    return;

  if (perc == 0)
    ClearProgress();
  else
    fprintf(stderr, "--%3d%%--\b\b\b\b\b\b\b\b", perc);

  progress_shown = perc;
}

void ProgressEnd(void)
{
  if (progress_active && !disable_progress)
    ClearProgress();

  progress_active = FALSE;
}
