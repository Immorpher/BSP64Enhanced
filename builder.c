//------------------------------------------------------------------------
// BUILDER : Doom 64 node-building driver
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

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <ctype.h>
#include <math.h>
#include <limits.h>
#include <assert.h>

#include "blockmap.h"
#include "level.h"
#include "node.h"
#include "seg.h"
#include "structs.h"
#include "util.h"
#include "wad.h"
#include "false_surface.h"


const build_options_t *cur_info = NULL;
build_state_t *cur_state = NULL;



const build_options_t default_buildinfo =
{
  .factor = DEFAULT_FACTOR,
  .block_limit = DEFAULT_BLOCK_LIMIT
};

const build_state_t default_buildcomms = { 0 };


/* ----- option parsing ----------------------------- */

#define EXTRA_BLOCK  10  /* includes terminating NULL */

static void AddExtraFile(build_options_t *info, char *str)
{
  int count = 0;
  int space;

  if (! info->extra_files)
  {
    info->extra_files = (char **)
        UtilCalloc(EXTRA_BLOCK * sizeof(char *));

    info->extra_files[0] = str;
    info->extra_files[1] = NULL;

    return;
  }

  while (info->extra_files[count])
    count++;

  space = EXTRA_BLOCK - 1 - (count % EXTRA_BLOCK);

  if (space == 0)
  {
    info->extra_files = (char **) UtilRealloc((void *)info->extra_files,
        (count + 1 + EXTRA_BLOCK) * sizeof(char *));
  }

  info->extra_files[count]   = str;
  info->extra_files[count+1] = NULL;
}

#define HANDLE_BOOLEAN(name, field)  \
    if (UtilStrCaseCmp(opt_str, name) == 0)  \
    {  \
      info->field = TRUE;  \
      argv++; argc--;  \
      continue;  \
    }

#define HANDLE_BOOLEAN2(abbrev, name, field)  \
    HANDLE_BOOLEAN(abbrev, field)  \
    HANDLE_BOOLEAN(name, field)

build_result_t ParseBuildArgs(build_options_t *info,
    build_state_t *comms,
    char *const *argv, int argc)
{
  const char *opt_str;
  int num_files = 0;
  int got_output = FALSE;

  cur_state = comms;
  SetErrorMsg("(Unknown Problem)");

  while (argc > 0)
  {
    if (argv[0][0] != '-')
    {
      // --- ORDINARY FILENAME ---

      if (got_output)
      {
        SetErrorMsg("Input filenames must precede the -o option");
        cur_state = NULL;
        return BUILD_BAD_ARGS;
      }

      if (num_files >= 1)
      {
        AddExtraFile(info, UtilStrDup(argv[0]));
      }
      else
      {
        free(info->input_file);
        info->input_file = UtilStrDup(argv[0]);
      }

      num_files++;

      argv++; argc--;
      continue;
    }

    // --- AN OPTION ---

    opt_str = &argv[0][1];

    // handle GNU style options beginning with '--'
    if (opt_str[0] == '-')
      opt_str++;

    if (UtilStrCaseCmp(opt_str, "o") == 0)
    {
      if (got_output)
      {
        SetErrorMsg("The -o option cannot be used more than once");
        cur_state = NULL;
        return BUILD_BAD_ARGS;
      }

      if (num_files >= 2)
      {
        SetErrorMsg("Cannot use -o with multiple input files.");
        cur_state = NULL;
        return BUILD_BAD_ARGS;
      }

      if (argc < 2 || argv[1][0] == '-')
      {
        SetErrorMsg("Missing filename for the -o option");
        cur_state = NULL;
        return BUILD_BAD_ARGS;
      }

      free(info->output_file);
      info->output_file = UtilStrDup(argv[1]);

      got_output = TRUE;

      argv += 2; argc -= 2;
      continue;
    }

    if (UtilStrCaseCmp(opt_str, "factor") == 0 ||
        UtilStrCaseCmp(opt_str, "c") == 0)
    {
      if (argc < 2)
      {
        SetErrorMsg("Missing factor value");
        cur_state = NULL;
        return BUILD_BAD_ARGS;
      }

      info->factor = (int) strtol(argv[1], NULL, 10);
      info->factor_given = TRUE;

      argv += 2; argc -= 2;
      continue;
    }

    if (UtilStrCaseCmp(opt_str, "maxblock") == 0 ||
        UtilStrCaseCmp(opt_str, "b") == 0)
    {
      if (argc < 2)
      {
        SetErrorMsg("Missing maxblock value");
        cur_state = NULL;
        return BUILD_BAD_ARGS;
      }

      info->block_limit = (int) strtol(argv[1], NULL, 10);

      argv += 2; argc -= 2;
      continue;
    }

    HANDLE_BOOLEAN2("q",  "quiet",      quiet)
    HANDLE_BOOLEAN2("f",  "fast",       fast)
    HANDLE_BOOLEAN2("w",  "warn",       mini_warnings)
    HANDLE_BOOLEAN2("e",  "compedge",   comp_edge)
    HANDLE_BOOLEAN2("nb", "noblockrem", no_block_rem)
    HANDLE_BOOLEAN2("xr", "noreject",   no_reject)
    HANDLE_BOOLEAN2("xp", "noprog",     no_progress)

    HANDLE_BOOLEAN2("m",  "mergevert",   merge_vert)
    HANDLE_BOOLEAN2("s",  "skipselfref", skip_self_ref)
    HANDLE_BOOLEAN2("xu", "noprune",     no_prune)
    HANDLE_BOOLEAN2("xt", "notrials",    no_trials)
    HANDLE_BOOLEAN2("xo", "noorigin",    no_origin_search)
    HANDLE_BOOLEAN2("n", "n64", n64)
    HANDLE_BOOLEAN("unbake", unbake)

    // to err is human...
    HANDLE_BOOLEAN("noprogress",  no_progress)

    // ignore these options for backwards compatibility
    if (UtilStrCaseCmp(opt_str, "fresh") == 0 ||
        UtilStrCaseCmp(opt_str, "keepdummy") == 0 ||
        UtilStrCaseCmp(opt_str, "keepsec") == 0 ||
        UtilStrCaseCmp(opt_str, "keepsect") == 0)
    {
      argv++; argc--;
      continue;
    }

    SetErrorMsg("Unknown option: %s", argv[0]);

    cur_state = NULL;
    return BUILD_BAD_ARGS;
  }

  cur_state = NULL;
  return BUILD_OK;
}

build_result_t CheckBuildInfo(build_options_t *info,
    build_state_t *comms)
{
  cur_state = comms;
  SetErrorMsg("(Unknown Problem)");

  info->same_filenames = FALSE;
  info->missing_output = FALSE;

  if (!info->input_file || info->input_file[0] == 0)
  {
    SetErrorMsg("Missing input filename !");
    return BUILD_BAD_ARGS;
  }

  if (!info->output_file || info->output_file[0] == 0)
  {
    // no -o given: write "<input name>_nodes.wad" next to the input
    char buffer[512];
    char *dot_pos;

    free(info->output_file);

    strncpy(buffer, info->input_file, 480);
    buffer[480] = 0;

    dot_pos = strrchr(buffer, '.');

    if (dot_pos && ! strchr(dot_pos, '/') && ! strchr(dot_pos, '\\'))
      *dot_pos = 0;

    strcat(buffer, "_nodes.wad");

    info->output_file = UtilStrDup(buffer);
    info->missing_output = TRUE;
  }

  if (UtilStrCaseCmp(info->input_file, info->output_file) == 0)
  {
    info->load_all = TRUE;
    info->same_filenames = TRUE;
  }

  if (info->factor <= 0 || info->factor > 32)
  {
    info->factor = DEFAULT_FACTOR;
    SetErrorMsg("Bad factor value !");
    return BUILD_BAD_INFO;
  }

  if (info->block_limit < 1000 || info->block_limit > 64000)
  {
    info->block_limit = DEFAULT_BLOCK_LIMIT;
    SetErrorMsg("Bad blocklimit value !");
    return BUILD_BAD_INFO;
  }

  return BUILD_OK;
}


/* ----- build nodes for a single level --------------------------- */

// Build a candidate tree, leaving its level data live for scoring/saving.
// Temporary spatial structures and cuts are not part of the finished tree.
static build_result_t BuildLevelTree(int preset, node_t **root)
{
  superblock_t *seg_list;
  bbox_t seg_bbox;
  subsec_t *root_sub;
  build_result_t ret;

  ProgressStart(1000);
  cur_state->build_pos = 0;

  LoadLevel();
  InitBlockmap();
  SetCostPreset(preset);

  seg_list = CreateSegs();
  FindLimits(seg_list, &seg_bbox);
  ret = BuildNodes(seg_list, root, &root_sub, 0, &seg_bbox);
  FreeSuper(seg_list);

  if (ret == BUILD_OK)
  {
    ClockwiseBspTree(*root);
    CompactBspTree(*root);
    if (cur_info->n64)
      N64FixLeafOrigins();
  }

  FreeQuickAllocCuts();
  FreeQuickAllocSupers();
  return ret;
}

static build_result_t FinishLevelTree(node_t *root)
{
  PrintVerbose("Built %d NODES, %d SSECTORS, %d SEGS, %d VERTEXES\n",
      num_nodes, num_subsecs, num_segs, num_vertices);

  if (root)
    PrintVerbose("Heights of left and right subtrees = (%d,%d)\n",
        ComputeBspHeight(root->r.node), ComputeBspHeight(root->l.node));

  SaveLevel(root);
  return FalseSurfaceBuild();
}

static build_result_t BuildLevelOnce(int preset)
{
  node_t *root;
  build_result_t ret = BuildLevelTree(preset, &root);
  if (ret == BUILD_OK)
    ret = FinishLevelTree(root);
  FreeLevel();
  return ret;
}

// Keep exactly the same scoring and tie-breaking as the old trials,
// but transfer the complete winner to the output stage. InitBlockmap()
// runs before any preset-dependent splits, so all candidates share the
// same initial grid (including those which generate N64 helper lines).
static build_result_t BuildLevelTrials(int last)
{
  level_snapshot_t *winner = NULL;
  trial_log_t *winner_log = NULL;
  node_t *winner_root = NULL;
  long best_score = 0;
  int i;
  build_result_t ret = BUILD_OK;

  for (i = 1; i <= last; i++)
  {
    node_t *root;
    trial_log_t *log;
    long score;

    BeginTrialLog();
    ret = BuildLevelTree(i, &root);
    log = EndTrialLog();

    if (ret != BUILD_OK)
    {
      FinishTrialLog(log, FALSE);
      FreeLevel();
      break;
    }

    score = ComputeTreeScore();
    if (!winner || score < best_score)
    {
      RetainLevel(&winner);
      FinishTrialLog(winner_log, FALSE);
      winner_root = root;
      winner_log = log;
      best_score = score;
    }
    else
    {
      FinishTrialLog(log, FALSE);
      FreeLevel();
    }
  }

  if (winner)
  {
    RestoreLevel(&winner);
    FinishTrialLog(winner_log, ret == BUILD_OK);
    if (ret == BUILD_OK)
      ret = FinishLevelTree(winner_root);
    FreeLevel();
  }
  return ret;
}

// Levels with more linedefs than this only use the first (best all-round)
// preset: the other presets rarely win on large maps (and then only by a
// fraction of a percent), while each extra trial costs seconds there.
#define TRIALS_LINEDEF_LIMIT  4000

static build_result_t HandleLevel(void)
{
  build_result_t ret;

  int best_preset = 0;

  ret = FalseSurfaceCheck();
  if (ret != BUILD_OK || cur_info->unbake) return ret;

  // Unless the user picked a split cost with -c (or asked for -fast or
  // -notrials), the tree is built with the trial cost presets, and the
  // preset with the best tree-dependent lump score is retained for output.
  if (! cur_info->no_trials && ! cur_info->factor_given && ! cur_info->fast)
  {
    const lump_t *lines = FindLevelLump("LINEDEFS");
    int num_lines = lines ? (lines->length / sizeof(raw_linedef_t)) : 0;
    int last = (num_lines > TRIALS_LINEDEF_LIMIT) ? 1 : (NUM_COST_PRESETS - 1);

    best_preset = 1;

#ifdef BSP_TUNING
    if (getenv("BSP_ONLY"))
      last = 1;
#endif

    if (last > 1)
      return BuildLevelTrials(last);
  }

#ifdef BSP_TUNING
  if (getenv("BSP_ONLY"))
    best_preset = atoi(getenv("BSP_ONLY"));
#endif

  return BuildLevelOnce(best_preset);
}


/* ----- main routine -------------------------------------- */

build_result_t BuildWadNodes(const build_options_t *info,
    build_state_t *comms)
{
  build_result_t ret = BUILD_OK;

  cur_info  = info;
  cur_state = comms;

  cur_state->total_big_warn = 0;
  cur_state->total_small_warn = 0;

  // sanity check
  if (!cur_info->input_file  || cur_info->input_file[0] == 0 ||
      !cur_info->output_file || cur_info->output_file[0] == 0)
  {
    SetErrorMsg("INTERNAL ERROR: Missing in/out filename !");
    return BUILD_BAD_ARGS;
  }

  InitDebug();
  InitEndian();
 
  if (info->missing_output)
    PrintMsg("* No output file specified. Using: %s\n\n", info->output_file);

  if (info->same_filenames)
    PrintMsg("* Output file is same as input file.\n\n");

  // opens and reads directory from the input wad
  ret = ReadWadFile(cur_info->input_file);

  if (ret != BUILD_OK)
  {
    TermDebug();
    return ret;
  }

  if (CountLevels() <= 0)
  {
    CloseWads();
    TermDebug();

    SetErrorMsg("No levels found in wad !");
    return BUILD_ERROR;
  }
   
  PrintMsg("\n");
  PrintVerbose("Creating nodes using tunable factor of %d\n", info->factor);

  // loop over each level in the wad
  while (FindNextLevel())
  {
    ret = HandleLevel();
    FalseSurfaceClearRecovery();

    if (ret != BUILD_OK)
      break;

  }

  ProgressEnd();

  // writes all the lumps to the output wad
  if (ret == BUILD_OK)
  {
    ret = WriteWadFile(cur_info->output_file);

    PrintMsg("\n");
    PrintMsg("Total serious warnings: %d\n", cur_state->total_big_warn);
    PrintMsg("Total minor warnings: %d\n", cur_state->total_small_warn);

    ReportFailedLevels();
  }

  // close wads and free memory
  CloseWads();

  TermDebug();

  cur_info  = NULL;
  cur_state = NULL;

  return ret;
}

