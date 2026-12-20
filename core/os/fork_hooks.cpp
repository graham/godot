/**************************************************************************/
/*  fork_hooks.cpp                                                        */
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

#include "fork_hooks.h"

#include "core/error/error_macros.h"

// A fixed table, filled and read on the main thread only (registration happens while the servers start, and the
// fork server runs on the main thread), so no lock and no allocation.
static const int MAX_FORK_HOOKS = 16;

struct ForkHook {
	const char *name = nullptr;
	ForkHooks::StopFunc stop = nullptr;
	ForkHooks::StartFunc start = nullptr;
	void *userdata = nullptr;
	bool stopped = false;
};

static ForkHook fork_hooks[MAX_FORK_HOOKS];
static int fork_hook_count = 0;

void ForkHooks::add(const char *p_name, StopFunc p_stop, StartFunc p_start, void *p_userdata) {
	for (int i = 0; i < fork_hook_count; i++) {
		if (fork_hooks[i].userdata == p_userdata) {
			return; // Already registered (a driver initialized twice).
		}
	}
	ERR_FAIL_COND_MSG(fork_hook_count >= MAX_FORK_HOOKS, "Too many fork hooks.");
	ForkHook &hook = fork_hooks[fork_hook_count++];
	hook.name = p_name;
	hook.stop = p_stop;
	hook.start = p_start;
	hook.userdata = p_userdata;
	hook.stopped = false;
}

void ForkHooks::remove(void *p_userdata) {
	for (int i = 0; i < fork_hook_count; i++) {
		if (fork_hooks[i].userdata != p_userdata) {
			continue;
		}
		for (int j = i + 1; j < fork_hook_count; j++) {
			fork_hooks[j - 1] = fork_hooks[j];
		}
		fork_hook_count--;
		fork_hooks[fork_hook_count] = ForkHook();
		return;
	}
}

bool ForkHooks::stop_all(const char **r_failed) {
	for (int i = fork_hook_count - 1; i >= 0; i--) {
		ForkHook &hook = fork_hooks[i];
		if (hook.stopped) {
			continue;
		}
		if (!hook.stop(hook.userdata)) {
			if (r_failed) {
				*r_failed = hook.name;
			}
			start_all();
			return false;
		}
		hook.stopped = true;
	}
	return true;
}

void ForkHooks::start_all() {
	for (int i = 0; i < fork_hook_count; i++) {
		ForkHook &hook = fork_hooks[i];
		if (!hook.stopped) {
			continue;
		}
		hook.start(hook.userdata);
		hook.stopped = false;
	}
}
