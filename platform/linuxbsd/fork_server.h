/**************************************************************************/
/*  fork_server.h                                                         */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/
/* Copyright (c) 2014-present Godot Engine contributors (see AUTHORS.md). */
/* Copyright (c) 2007-2014 Juan Linietsky, Ariel Manzur.                  */
/*                                                                        */
/* Permission is hereby granted, free of charge, to any person obtaining  */
/* a copy of this software and associated documentation files (the        */
/* "Software"), to deal in the Software without restriction, including    */
/* without limitation the rights to use, copy, modify, merge, publish,    */
/* distribute, sublicense, and/or sell copies of the Software, and to     */
/* permit persons to whom the Software is furnished to do so, subject to  */
/* the following conditions:                                              */
/*                                                                        */
/* The above copyright notice and this permission notice shall be         */
/* included in all copies or substantial portions of the Software.        */
/*                                                                        */
/* THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,        */
/* EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF     */
/* MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. */
/* IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY   */
/* CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,   */
/* TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE      */
/* SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.                 */
/**************************************************************************/

#pragma once

// A FORK SERVER (a "zygote"): boot the engine and the project once, then run each requested scene in a fork() of that
// booted process, so a batch of short headless runs pays for one boot instead of one each.
//
// Turned on by the environment, not a command-line word, so the word list the project sees is the one it would see
// without it: GODOT_FORK_SERVER=<unix socket path>. After GODOT_FORK_SERVER_FRAMES (default 2) frames the server stops
// every engine-owned thread (core/os/fork_hooks.h), calls `_fork_prepare()` on every node that has it (a script's own
// threads), checks the process has one thread left, listens on the socket and stops iterating. Each request is lines of
// text ending in RUN, with the client's stdin, stdout and stderr passed as SCM_RIGHTS:
//   ARG <word>       the command line as a fresh run would be given it (engine words, the scene, `--`, user words)
//   SCENE <word>     which of those words is the scene to run
//   ENV <NAME=value> set in the child (on top of the server's environment)
//   EXIT full        let the child run the engine's whole shutdown (default: free the tree, flush, _exit)
//   RUN
// The server answers `PID <pid>` and, when it has reaped the child, `EXIT <code>` or `SIGNAL <number>`. A client that
// closes its connection before then takes its child with it (SIGKILL). `QUIT` waits for running children, starts the
// threads again and ends the server normally.
//
// The child: its stdio is the client's; the request's environment and words are set; the tick clock resumes where the
// parent stopped iterating; the random seed is drawn again; the threads are started again; `_fork_child()` is called on
// every node that has it; the server's scene is freed and the requested one is loaded and added as the main scene, as
// Main::start does. Linux only: the thread check reads /proc/self/task.
#include "core/string/ustring.h"
#include "core/templates/list.h"

class ForkServer {
public:
	// The child's words (OS::set_cmdline is protected; OS_LinuxBSD names this class a friend).
	static void set_child_cmdline(const List<String> &p_args, const List<String> &p_user_args);

	// Reads the environment; call once before the main loop.
	static void initialize();
	// Call after each Main::iteration() that did not end the loop. Blocks for ever in the server; returns in a child.
	static void after_iteration();
	static bool is_child();
	// A child ends without Main::cleanup() unless its request said EXIT full.
	static bool child_skips_cleanup();
};
