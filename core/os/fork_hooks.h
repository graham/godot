/**************************************************************************/
/*  fork_hooks.h                                                          */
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

// Every part of the engine that keeps a thread of its own alive while the engine idles registers here, so that a
// process about to fork() (the Linux --fork-server) can stop each thread first and start it again afterwards.
// fork() copies only the calling thread: a thread that is not stopped is simply missing in the child, and any lock
// it held stays held there for ever. Nothing here runs unless a fork server asks; registering costs one entry.
class ForkHooks {
public:
	// Returns false when the thread could not be stopped (the fork is then refused, not attempted).
	typedef bool (*StopFunc)(void *p_userdata);
	typedef void (*StartFunc)(void *p_userdata);

	static void add(const char *p_name, StopFunc p_stop, StartFunc p_start, void *p_userdata);
	static void remove(void *p_userdata);

	// Stops every registered thread, last registered first. On a failure the ones already stopped are started
	// again and the failing hook's name is returned in r_failed.
	static bool stop_all(const char **r_failed);
	// Starts every stopped thread again, first registered first.
	static void start_all();
};
