//------------------------------------------------------------------------
// MAIN : Command-line version main program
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
#include <string.h>
#include <stdarg.h>
#include <ctype.h>
#include <math.h>
#include <limits.h>
#include <assert.h>

#include "display.h"
#include "util.h"


static build_options_t info;
static build_state_t comms;


/* ----- user information ----------------------------- */

static void ShowTitle(void)
{

  TextPrintMsg("\n"
  "[[ BSP64 Enhanced v1.1 ]]\n"
  "Based on DMA-BSP by Diema, which in turn is based on...\n"
  "D64BSP by Kaiser, which in turn is based on...\n"
  "GLBSP by Andrew Apted, which in turn is based on...\n"
  "BSP 2.3. Further credits follow this message.\n\n");
}

static void ShowInfo(void)
{
  TextPrintMsg(
    "Additional credits go to :-\n"
    "  Zokum		              for explaining map compression\n"
    "  Janis Legzdinsh            for fixing up Hexen support\n"
    "  Andy Baker & Marc Pullen   for their invaluable help\n"
    "  Colin Reed & Lee Killough  for creating the original BSP\n"
    "  Matt Fell                  for the Doom Specs\n"
    "  Raphael Quinet             for DEU and the original idea\n"
    "  ... and everyone who helped with the original BSP.\n"
    "\n");

  TextPrintMsg(
    "This program is free software, under the terms of the GNU General\n"
    "Public License, and comes with ABSOLUTELY NO WARRANTY.  See the\n"
    "accompanying documentation for more details.\n"
    "\n"
    "Usage: BSP64Enhanced [options] input.wad ... [-o output.wad]\n"
    "Or:    BSP64Enhanced @arg_file.rsp\n"
    "\n"
    "For a list of the available options, type: BSP64Enhanced -help\n"
  );
}

static void ShowOptions(void)
{
  TextPrintMsg(
    "Usage: BSP64Enhanced [options] input.wad ... [-o output.wad]\n"
    "\n"
    "General Options:\n"
    "  -q  -quiet         Quieter output, no level stats\n"
    "  -f  -fast          Use faster partition selection; skip trial and origin searches\n"
    "  -w  -warn          Show extra warning messages\n"
    "  -xr -noreject      Don't clobber the REJECT map\n"
    "  -n  -n64           Split subsectors to prevent N64 texture distortion\n"
    "      -unbake        Restore editable ENHANCED maps without nodebuilding\n"
    "  -e  -compedge      Compress edges by blockmap removal\n"
	"  -nb -noblockrem    Don't remove lines from blockmap\n"
    "\n");

  TextPrintMsg(
    "Advanced Options:\n"
    "  -m  -mergevert     Merge duplicate vertices\n" 
    "  -b  -maxblock ###  Sets the BLOCKMAP truncation limit\n"
    "  -c  -factor ###    Sets the cost assigned to SEG splits\n"
    "  -xp -noprog        Don't show progress indicator\n"
    "  -xu -noprune       Never prune linedefs or sidedefs\n"
	"  -s  -skipselfref   Ignore self referencing lines\n"
    "  -xt -notrials      Build the tree once with the classic cost\n"
    "  -xo -noorigin      Do not search for the smallest blockmap origin\n"
  );
}

static void ShowDivider(void)
{
  TextPrintMsg("\n------------------------------------------------------------\n\n");
}

static int FileExists(const char *filename)
{
  FILE *fp = fopen(filename, "rb");

  if (fp)
  {
    fclose(fp);
    return TRUE;
  }

  return FALSE;
}


/* ----- response files ----------------------------- */

#define RESP_MAX_ARGS  1000
#define MAX_WORD_LEN   4000

static char *resp_argv[RESP_MAX_ARGS+4];
static int resp_argc;

static char word_buffer[MAX_WORD_LEN+4];


static void AddArg(const char *str)
{
  if (resp_argc >= RESP_MAX_ARGS)
    TextFatalError("Error: Too many options! (limit is %d)\n", RESP_MAX_ARGS);

  resp_argv[resp_argc++] = UtilStrDup(str);
}

static void ProcessResponseFile(const char *filename)
{
  int word_len = 0;
  int in_quote = 0;
 
  FILE *fp = fopen(filename, "rb");

  if (! fp)
    TextFatalError("Error: Cannot find RESPONSE file: %s\n", filename);

  // the word buffer is always kept NUL-terminated
  word_buffer[0] = 0;

  for (;;)
  {
    int ch = fgetc(fp);

    if (ch == EOF)
      break;

    if (isspace(ch) && !in_quote)
    {
      if (word_len > 0)
        AddArg(word_buffer);

      word_len = 0;
      in_quote = 0;

      continue;
    }

    if ((ch == '\n' || ch == '\r') && in_quote)
      break;  // causes the unclosed-quotes error

    if (ch == '"')
    {
      in_quote = ! in_quote;
      continue;
    }

    if (word_len >= MAX_WORD_LEN)
      TextFatalError("Error: option in RESPONSE file too long (limit %d chars)\n",
          MAX_WORD_LEN);

    word_buffer[word_len++] = ch;
    word_buffer[word_len] = 0;
  }

  if (in_quote)
    TextFatalError("Error: unclosed quotes in RESPONSE file\n");

  if (word_len > 0)
    AddArg(word_buffer);

  fclose(fp);
}

static void BuildArgumentList(int argc, char **argv)
{
  for (; argc > 0; argv++, argc--)
  {
    if (argv[0][0] == '@')
    {
      ProcessResponseFile(argv[0] + 1);
      continue;
    }

    AddArg(*argv);
  }

  resp_argv[resp_argc] = NULL;
}

static void FreeArgumentList(void)
{
  while (--resp_argc >= 0)
  {
    free(resp_argv[resp_argc]);
  }
}


/* ----- main program ----------------------------- */

int main(int argc, char **argv)
{
  int extra_idx = 0;

  TextStartup();

  ShowTitle();

  // skip program name itself
  argv++, argc--;
  
  if (argc <= 0)
  {
    ShowInfo();
    exit(1);
  }

  if (strcmp(argv[0], "/?") == 0 || strcmp(argv[0], "-h") == 0 ||
      strcmp(argv[0], "-help") == 0 || strcmp(argv[0], "--help") == 0 ||
      strcmp(argv[0], "-HELP") == 0 || strcmp(argv[0], "--HELP") == 0)
  {
    ShowOptions();
    exit(1);
  }

  BuildArgumentList(argc, argv);

  info  = default_buildinfo;
  comms = default_buildcomms;

  if (BUILD_OK != ParseBuildArgs(&info, &comms, resp_argv, resp_argc))
  {
    TextFatalError("Error: %s\n", comms.message ? comms.message : 
        "(Unknown error when parsing args)");
  }

  if (info.extra_files)
  {
    int ext_j;

    /* Catch a missing -o before the output filename. */

    if (info.input_file && info.extra_files[0] && ! info.extra_files[1] &&
        FileExists(info.input_file) && ! FileExists(info.extra_files[0]))
    {
      TextFatalError("Error: Cannot find WAD file: %s ("
          "Maybe you forgot -o)\n", info.extra_files[0]);
    }

    /* balk NOW if any of the input files doesn't exist */

    if (! FileExists(info.input_file))
      TextFatalError("Error: Cannot find WAD file: %s\n",
          info.input_file);

    for (ext_j = 0; info.extra_files[ext_j]; ext_j++)
    {
      if (FileExists(info.extra_files[ext_j]))
        continue;

      TextFatalError("Error: Cannot find WAD file: %s\n",
          info.extra_files[ext_j]);
    }
  }

  /* process each input file */

  for (;;)
  {
    if (BUILD_OK != CheckBuildInfo(&info, &comms))
    {
      TextFatalError("Error: %s\n", comms.message ? comms.message : 
          "(Unknown error when checking args)");
    }

    if (info.no_progress)
      TextDisableProgress();

    if (BUILD_OK != BuildWadNodes(&info, &comms))
    {
      TextFatalError("Error: %s\n", comms.message ? comms.message : 
          "(Unknown error during build)");
    }

    /* when there are extra input files, process them too */

    if (! info.extra_files || ! info.extra_files[extra_idx])
      break;

    ShowDivider();

    free(info.input_file);
    free(info.output_file);

    info.input_file  = UtilStrDup(info.extra_files[extra_idx]);
    info.output_file = NULL;

    extra_idx++;
  }

  FreeArgumentList();

  free(info.input_file);
  free(info.output_file);
  if (info.extra_files)
  {
    int i;
    for (i = 0; info.extra_files[i]; i++)
      free(info.extra_files[i]);
    free(info.extra_files);
  }
  free(comms.message);

  return 0;
}

