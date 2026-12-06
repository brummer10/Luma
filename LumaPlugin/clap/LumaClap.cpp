/*
 * LumaClap.cpp
 *
 * Binds the generic CLAP wrapper of THAP to the Luma plugin. Build this
 * translation unit with -DCLAPIPLUG (see the Makefile).
 *
 * The wrapper comes first: the headers of libxputty, that LumaPlugin.cc
 * includes, define macros that the headers of the wrapper don't like.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "../../THAP/clap/CLAPWrapper.cpp"
#include "../LumaPlugin.cc"
