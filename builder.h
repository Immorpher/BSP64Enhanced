//------------------------------------------------------------------------
// BUILDER.H : Doom 64 node-building driver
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

#ifndef BSP64_BUILDER_H
#define BSP64_BUILDER_H


// certain GCC attributes can be useful
#undef GCCATTR
#ifdef __GNUC__
#define GCCATTR(xyz)  __attribute__ (xyz)
#else
#define GCCATTR(xyz)  /* nothing */
#endif


#ifdef __cplusplus
extern "C" {
#endif // __cplusplus


/* ----- basic types --------------------------- */

typedef signed char  sint8_g;
typedef signed short sint16_g;
typedef signed int   sint32_g;
   
typedef unsigned char  uint8_g;
typedef unsigned short uint16_g;
typedef unsigned int   uint32_g;

typedef double float_g;
typedef double angle_g;  // degrees, 0 is E, 90 is N

// boolean type
typedef int boolean_g;

#ifndef FALSE
#define FALSE  0
#endif
#ifndef TRUE
#define TRUE   1
#endif

#ifdef _WIN32
	#pragma warning(disable:4244)
	#pragma warning(disable:4018)
	#pragma warning(disable:4761)
#endif


/* ----- complex types --------------------------- */

// Node Build Information Structure 
//
// Memory note: when changing the string values here (and in
// build_state_t) they should be freed using BuildFreeString() and
// allocated with BuildStrDup().  The application has the final
// responsibility to free the strings in here.
// 
typedef struct build_options_s
{
  const char *input_file;
  const char *output_file;

  // pointer to a NULL terminated array of strings containing extra
  // input filenames.  Normally this field is NULL.  When there are
  // extra filenames, 'output_file' will be NULL (and a name is derived).
  const char **extra_files;

  int factor;

  boolean_g no_reject;
  boolean_g no_progress;
  boolean_g quiet;
  boolean_g mini_warnings;
  boolean_g comp_edge;
  boolean_g no_block_rem;
  boolean_g fast;

  boolean_g load_all;
  boolean_g no_prune;
  boolean_g merge_vert;
  boolean_g skip_self_ref;
  boolean_g no_trials;      // build only once, with the classic cost
  boolean_g factor_given;   // -c was used (implies no_trials)
  boolean_g no_origin_search; // use the usual blockmap origin only
  boolean_g n64;              // split subsectors whose flat texture coords overflow

  boolean_g unbake;           // restore editable ENHANCED data, without building

  int block_limit;

  // private stuff -- values computed in ParseBuildArgs or
  // CheckBuildInfo that need to be passed to BuildWadNodes.

  boolean_g missing_output;
  boolean_g same_filenames;
}
build_options_t;

// Build state, owned by the command-line driver.
typedef struct build_state_s
{
  const char *message;
  int total_small_warn, total_big_warn;
  int build_pos, file_pos;
}
build_state_t;

// Default build info and comms
extern const build_options_t default_buildinfo;
extern const build_state_t default_buildcomms;


/* -------- engine prototypes ----------------------- */

typedef enum
{
  // everything went peachy keen
  BUILD_OK = 0,

  // an unknown error occurred (this is the catch-all value)
  BUILD_ERROR,

  // the arguments were bad/inconsistent.
  BUILD_BAD_ARGS,

  // the info was bad/inconsistent, but has been fixed
  BUILD_BAD_INFO,

  // file errors
  BUILD_READ_ERROR,
  BUILD_WRITE_ERROR
}
build_result_t;

// parses the arguments, modifying the 'info' structure accordingly.
// Returns BUILD_OK if all went well, otherwise another error code.
// On error, comms->message describes the invalid option or value.
// The argument array excludes the executable name.
//
build_result_t ParseBuildArgs(build_options_t *info,
    build_state_t *comms,
    const char ** argv, int argc);

// checks the node building parameters in 'info'.  If they are valid,
// returns BUILD_OK, otherwise an error code is returned.  This
// routine should always be called shortly before BuildWadNodes().
// Note that when 'output_file' is NULL, this routine will silently
// update it to "<input name>_nodes.wad".
//
// BUILD_BAD_INFO indicates an invalid setting. The command-line driver
// reports the error and stops.
//
// If there are multiple input files (extra_files is non-NULL), this
// routine should be called once for each input file, setting the
// 'output_file' field to NULL each time.
//
build_result_t CheckBuildInfo(build_options_t *info,
    build_state_t *comms);

// Build the native Doom 64 nodes for each level in the input WAD.
// On failure, comms->message describes the error.
build_result_t BuildWadNodes(const build_options_t *info,
    build_state_t *comms);

// String memory routines used by the command-line parser. Accept NULL.
const char *BuildStrDup(const char *str);
void BuildFreeString(const char *str);


#ifdef __cplusplus
}
#endif // __cplusplus

#endif /* BSP64_BUILDER_H */
