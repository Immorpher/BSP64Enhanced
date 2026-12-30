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

#ifndef __CMDLINE_DISPLAY_H__
#define __CMDLINE_DISPLAY_H__


void TextStartup(void);
void TextDisableProgress(void);

void TextFatalError(const char *str, ...) GCCATTR((format (printf, 1, 2), noreturn));
void TextPrintMsg(const char *str, ...) GCCATTR((format (printf, 1, 2)));

// One console progress indicator, reused for reading, building and writing.
void ProgressStart(int limit);
void ProgressSet(int count);
void ProgressEnd(void);

#endif /* __CMDLINE_DISPLAY_H__ */
