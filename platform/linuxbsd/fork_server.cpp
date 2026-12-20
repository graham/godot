/**************************************************************************/
/*  fork_server.cpp                                                       */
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

#include "fork_server.h"

#include "os_linuxbsd.h"

#include "core/config/project_settings.h"
#include "core/io/resource_loader.h"
#include "core/math/math_funcs.h"
#include "core/os/fork_hooks.h"
#include "core/os/os.h"
#include "drivers/unix/os_unix.h"
#include "scene/main/scene_tree.h"
#include "scene/main/window.h"
#include "scene/resources/packed_scene.h"

#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

struct ForkConnection {
	int fd = -1;
	LocalVector<uint8_t> pending; // Bytes read but not yet a whole line.
	LocalVector<int> stdio; // Descriptors passed with SCM_RIGHTS.
	Vector<String> args;
	Vector<String> env;
	String scene;
	bool full_exit = false;
	pid_t child = 0;
};

bool enabled = false;
bool child = false;
bool child_full_exit = false;
bool unsafe_no_quiesce = false; // Planted fault for the server's own test: fork with every thread still running.
bool unsafe_no_reseed = false; // Planted fault: every child draws the same random numbers.
int warm_frames = 2;
int frames_seen = 0;
String socket_path;
int listen_fd = -1;
uint64_t ready_ticks = 0;
LocalVector<ForkConnection *> connections;

void say(const char *p_text) {
	// The server's own log lines go to its stdout, unbuffered, so nothing is left in a buffer a child would inherit.
	fputs(p_text, stdout);
	fputc('\n', stdout);
	fflush(stdout);
}

void reply(ForkConnection *p_conn, const String &p_line) {
	if (p_conn->fd < 0) {
		return;
	}
	CharString text = (p_line + "\n").utf8();
	ssize_t sent = send(p_conn->fd, text.get_data(), text.length(), MSG_NOSIGNAL);
	(void)sent;
}

void close_stdio(ForkConnection *p_conn) {
	for (int fd : p_conn->stdio) {
		close(fd);
	}
	p_conn->stdio.clear();
}

void drop(ForkConnection *p_conn) {
	close_stdio(p_conn);
	if (p_conn->fd >= 0) {
		close(p_conn->fd);
		p_conn->fd = -1;
	}
	connections.erase(p_conn);
	memdelete(p_conn);
}

// Every thread but this one, as "tid:name" words; empty when the process is down to its main thread.
String other_threads() {
	String found;
	DIR *dir = opendir("/proc/self/task");
	if (!dir) {
		return "(no /proc/self/task)";
	}
	const pid_t self = getpid();
	while (struct dirent *entry = readdir(dir)) {
		if (entry->d_name[0] == '.' || atoi(entry->d_name) == self) {
			continue;
		}
		String name;
		char path[sizeof(entry->d_name) + 32];
		snprintf(path, sizeof(path), "/proc/self/task/%s/comm", entry->d_name);
		FILE *comm = fopen(path, "r");
		if (comm) {
			char line[64] = { 0 };
			if (fgets(line, sizeof(line), comm)) {
				name = String::utf8(line).strip_edges();
			}
			fclose(comm);
		}
		found += vformat("%s%s:%s", found.is_empty() ? "" : " ", entry->d_name, name);
	}
	closedir(dir);
	return found;
}

void end_server(int p_code) {
	SceneTree *tree = SceneTree::get_singleton();
	if (tree) {
		tree->quit(p_code);
	} else {
		OS::get_singleton()->set_exit_code(p_code);
	}
}

String scene_path_of(const String &p_word) {
	if (p_word.begins_with("res://") || p_word.begins_with("uid://")) {
		return p_word;
	}
	if (p_word.is_absolute_path()) {
		return ProjectSettings::get_singleton()->localize_path(p_word);
	}
	return "res://" + p_word;
}

// IN THE CHILD, straight after fork(): become the run the request describes.
void become_child(ForkConnection *p_conn) {
	child = true;
	child_full_exit = p_conn->full_exit;

	// Stdio is the client's; nothing of the server's stays open.
	for (int i = 0; i < 3; i++) {
		dup2(p_conn->stdio[i], i);
	}
	for (int fd : p_conn->stdio) {
		if (fd > 2) {
			close(fd);
		}
	}
	p_conn->stdio.clear();
	close(listen_fd);
	listen_fd = -1;
	for (ForkConnection *conn : connections) {
		if (conn->fd >= 0) {
			close(conn->fd);
			conn->fd = -1;
		}
	}

	for (const String &pair : p_conn->env) {
		const int eq = pair.find_char('=');
		if (eq > 0) {
			setenv(pair.substr(0, eq).utf8().get_data(), pair.substr(eq + 1).utf8().get_data(), 1);
		}
	}

	// The words: the server's own, with its scene word replaced by the request's (the request was checked to carry the
	// same engine words by the client), and the request's user words after `--`.
	SceneTree *tree = SceneTree::get_singleton();
	Node *server_scene = tree->get_current_scene();
	const String server_scene_path = server_scene ? server_scene->get_scene_file_path() : String();
	List<String> words;
	bool replaced = false;
	for (const String &word : OS::get_singleton()->get_cmdline_args()) {
		if (!replaced && !server_scene_path.is_empty() && (word == server_scene_path || scene_path_of(word) == server_scene_path)) {
			words.push_back(p_conn->scene);
			replaced = true;
		} else {
			words.push_back(word);
		}
	}
	if (!replaced) {
		words.push_back(p_conn->scene);
	}
	List<String> user_words;
	bool after = false;
	for (const String &word : p_conn->args) {
		if (after) {
			user_words.push_back(word);
		} else if (word == "--" || word == "++") {
			after = true;
		}
	}
	ForkServer::set_child_cmdline(words, user_words);

	// The clock goes on from where the server stopped iterating, so the first frame sees no idle gap.
	const uint64_t now = OS::get_singleton()->get_ticks_usec();
	if (now > ready_ticks) {
		OS_Unix::shift_ticks_start(now - ready_ticks);
	}

	if (!unsafe_no_reseed) {
		// SceneTree's constructor seeded from the time at boot, which every child shares.
		Math::seed((uint64_t(getpid()) << 32) ^ uint64_t(OS::get_singleton()->get_unix_time() * 1000000.0) ^ now);
		Math::randomize();
	}

	if (!unsafe_no_quiesce) {
		ForkHooks::start_all();
	}
	tree->get_root()->propagate_call("_fork_child");

	// The requested scene becomes the main scene, as Main::start adds it.
	if (server_scene) {
		tree->get_root()->remove_child(server_scene);
		memdelete(server_scene);
	}
	const String path = scene_path_of(p_conn->scene);
	Node *scene = nullptr;
	Ref<PackedScene> scene_data = ResourceLoader::load(path);
	if (scene_data.is_valid()) {
		scene = scene_data->instantiate();
	}
	if (!scene) {
		ERR_PRINT("Failed loading scene: " + path + ".");
		tree->quit(EXIT_FAILURE);
		return;
	}
	tree->add_current_scene(scene);
}

// Returns true in the child.
bool run_request(ForkConnection *p_conn) {
	if (p_conn->stdio.size() < 3) {
		reply(p_conn, "REFUSED no stdin, stdout and stderr were passed");
		return false;
	}
	if (p_conn->scene.is_empty()) {
		reply(p_conn, "REFUSED no SCENE");
		return false;
	}
	fflush(stdout);
	fflush(stderr);
	const pid_t pid = fork();
	if (pid < 0) {
		reply(p_conn, vformat("REFUSED fork failed: %s", strerror(errno)));
		return false;
	}
	if (pid == 0) {
		become_child(p_conn);
		return true;
	}
	close_stdio(p_conn);
	p_conn->child = pid;
	reply(p_conn, vformat("PID %d", pid));
	return false;
}

// Returns true in the child; sets r_quit on QUIT.
bool handle_line(ForkConnection *p_conn, const String &p_line, bool &r_quit) {
	if (p_line.begins_with("ARG ")) {
		p_conn->args.push_back(p_line.substr(4));
	} else if (p_line.begins_with("ENV ")) {
		p_conn->env.push_back(p_line.substr(4));
	} else if (p_line.begins_with("SCENE ")) {
		p_conn->scene = p_line.substr(6);
	} else if (p_line == "EXIT full") {
		p_conn->full_exit = true;
	} else if (p_line == "RUN") {
		if (p_conn->child == 0) {
			return run_request(p_conn);
		}
	} else if (p_line == "PING") {
		reply(p_conn, vformat("READY %d", getpid()));
	} else if (p_line == "QUIT") {
		r_quit = true;
	} else {
		reply(p_conn, "REFUSED unknown line: " + p_line);
	}
	return false;
}

// Reads what the connection has; returns true in the child. A closed connection ends its child.
bool read_connection(ForkConnection *p_conn, bool &r_quit) {
	uint8_t buffer[4096];
	char control[CMSG_SPACE(sizeof(int) * 8)];
	struct iovec iov = { buffer, sizeof(buffer) };
	struct msghdr msg = {};
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	msg.msg_control = control;
	msg.msg_controllen = sizeof(control);
	const ssize_t got = recvmsg(p_conn->fd, &msg, MSG_CMSG_CLOEXEC);
	for (struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg); cmsg; cmsg = CMSG_NXTHDR(&msg, cmsg)) {
		if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS) {
			const int count = (cmsg->cmsg_len - CMSG_LEN(0)) / sizeof(int);
			const int *fds = reinterpret_cast<const int *>(CMSG_DATA(cmsg));
			for (int i = 0; i < count; i++) {
				p_conn->stdio.push_back(fds[i]);
			}
		}
	}
	if (got <= 0) {
		if (got < 0 && (errno == EINTR || errno == EAGAIN)) {
			return false;
		}
		// The client is gone: so is its run.
		if (p_conn->child > 0) {
			kill(p_conn->child, SIGKILL);
			close_stdio(p_conn);
			close(p_conn->fd);
			p_conn->fd = -1; // Kept until reaped.
		} else {
			drop(p_conn);
		}
		return false;
	}
	for (ssize_t i = 0; i < got; i++) {
		if (buffer[i] != '\n') {
			p_conn->pending.push_back(buffer[i]);
			continue;
		}
		const String line = String::utf8(reinterpret_cast<const char *>(p_conn->pending.ptr()), p_conn->pending.size());
		p_conn->pending.clear();
		if (handle_line(p_conn, line, r_quit)) {
			return true;
		}
	}
	return false;
}

void reap() {
	int status = 0;
	pid_t pid;
	while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
		for (ForkConnection *conn : connections) {
			if (conn->child != pid) {
				continue;
			}
			if (WIFEXITED(status)) {
				reply(conn, vformat("EXIT %d", WEXITSTATUS(status)));
			} else if (WIFSIGNALED(status)) {
				reply(conn, vformat("SIGNAL %d", WTERMSIG(status)));
			}
			drop(conn);
			break;
		}
	}
}

int running_children() {
	int count = 0;
	for (ForkConnection *conn : connections) {
		count += conn->child > 0 ? 1 : 0;
	}
	return count;
}

// Stops the threads and serves until QUIT (returns in the server, which then quits) or a fork (returns in the child).
void serve() {
	SceneTree *tree = SceneTree::get_singleton();
	if (!tree) {
		ERR_PRINT("Fork server: the main loop is not a SceneTree; not serving.");
		OS::get_singleton()->set_exit_code(EXIT_FAILURE);
		return;
	}

	if (!unsafe_no_quiesce) {
		tree->get_root()->propagate_call("_fork_prepare");
		const char *failed = "";
		if (!ForkHooks::stop_all(&failed)) {
			ERR_PRINT(vformat("Fork server: the %s thread would not stop; not serving.", failed));
			end_server(EXIT_FAILURE);
			return;
		}
		// A joined thread can stay listed for a moment: pthread_join returns when the kernel clears the thread's tid, a little
		// before the task is released (measured: 2 of 32 pool threads still listed straight after the joins, at load 40).
		String others = other_threads();
		for (int wait = 0; wait < 200 && !others.is_empty(); wait++) {
			usleep(5000);
			others = other_threads();
		}
		if (!others.is_empty()) {
			ERR_PRINT("Fork server: threads still running after the stop, so a child could deadlock; not serving: " + others);
			ForkHooks::start_all();
			end_server(EXIT_FAILURE);
			return;
		}
	}

	listen_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	struct sockaddr_un address = {};
	address.sun_family = AF_UNIX;
	const CharString path = socket_path.utf8();
	if (listen_fd < 0 || path.length() >= (int)sizeof(address.sun_path)) {
		ERR_PRINT("Fork server: cannot make a socket at " + socket_path + ".");
		end_server(EXIT_FAILURE);
		return;
	}
	memcpy(address.sun_path, path.get_data(), path.length() + 1);
	unlink(path.get_data());
	if (bind(listen_fd, reinterpret_cast<struct sockaddr *>(&address), sizeof(address)) != 0 || listen(listen_fd, 64) != 0) {
		ERR_PRINT(vformat("Fork server: cannot listen at %s: %s.", socket_path, strerror(errno)));
		end_server(EXIT_FAILURE);
		return;
	}
	ready_ticks = OS::get_singleton()->get_ticks_usec();
	say(vformat("FORK_SERVER_READY pid=%d ticks_usec=%d threads=%s socket=%s", getpid(), ready_ticks,
			unsafe_no_quiesce ? "kept(unsafe)" : "stopped", socket_path)
					.utf8()
					.get_data());

	bool quit = false;
	while (!quit || running_children() > 0) {
		reap();
		LocalVector<struct pollfd> polled;
		if (!quit) {
			polled.push_back({ listen_fd, POLLIN, 0 });
		}
		LocalVector<ForkConnection *> order;
		for (ForkConnection *conn : connections) {
			if (conn->fd >= 0) {
				polled.push_back({ conn->fd, POLLIN, 0 });
				order.push_back(conn);
			}
		}
		const int ready = poll(polled.ptr(), polled.size(), 100);
		if (ready <= 0) {
			continue;
		}
		uint32_t first_conn = 0;
		if (!quit) {
			first_conn = 1;
			if (polled[0].revents & POLLIN) {
				const int fd = accept4(listen_fd, nullptr, nullptr, SOCK_CLOEXEC);
				if (fd >= 0) {
					ForkConnection *conn = memnew(ForkConnection);
					conn->fd = fd;
					connections.push_back(conn);
				}
			}
		}
		for (uint32_t i = first_conn; i < polled.size(); i++) {
			if (!(polled[i].revents & (POLLIN | POLLHUP | POLLERR))) {
				continue;
			}
			if (read_connection(order[i - first_conn], quit)) {
				return; // The child.
			}
		}
	}

	close(listen_fd);
	listen_fd = -1;
	unlink(path.get_data());
	for (ForkConnection *conn : LocalVector<ForkConnection *>(connections)) {
		drop(conn);
	}
	if (!unsafe_no_quiesce) {
		ForkHooks::start_all();
	}
	say("FORK_SERVER_QUIT");
	end_server(EXIT_SUCCESS);
}

} // namespace

void ForkServer::set_child_cmdline(const List<String> &p_args, const List<String> &p_user_args) {
	OS_LinuxBSD *os = static_cast<OS_LinuxBSD *>(OS::get_singleton());
	const CharString exec_path = os->get_executable_path().utf8();
	os->set_cmdline(exec_path.get_data(), p_args, p_user_args);
}

void ForkServer::initialize() {
	const char *path = getenv("GODOT_FORK_SERVER");
	if (!path || !path[0]) {
		return;
	}
	enabled = true;
	socket_path = String::utf8(path);
	const char *frames = getenv("GODOT_FORK_SERVER_FRAMES");
	if (frames && atoi(frames) > 0) {
		warm_frames = atoi(frames);
	}
	unsafe_no_quiesce = getenv("GODOT_FORK_SERVER_UNSAFE_NO_QUIESCE") != nullptr;
	unsafe_no_reseed = getenv("GODOT_FORK_SERVER_UNSAFE_NO_RESEED") != nullptr;
	// Neither the children nor any process the project starts may serve again.
	unsetenv("GODOT_FORK_SERVER");
	unsetenv("GODOT_FORK_SERVER_FRAMES");
	unsetenv("GODOT_FORK_SERVER_UNSAFE_NO_QUIESCE");
	unsetenv("GODOT_FORK_SERVER_UNSAFE_NO_RESEED");
}

void ForkServer::after_iteration() {
	if (!enabled || child) {
		return;
	}
	if (++frames_seen < warm_frames) {
		return;
	}
	enabled = false; // Serve once; a QUIT lets the engine end normally.
	serve();
}

bool ForkServer::is_child() {
	return child;
}

bool ForkServer::child_skips_cleanup() {
	return child && !child_full_exit;
}
