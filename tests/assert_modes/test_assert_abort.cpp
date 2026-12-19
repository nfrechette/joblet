////////////////////////////////////////////////////////////////////////////////
// The MIT License (MIT)
//
// Copyright (c) 2026 Nicholas Frechette & Joblet contributors
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in all
// copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
// SOFTWARE.
////////////////////////////////////////////////////////////////////////////////

#include <joblet/joblet_tree.h>

#if !defined(JOBLET_HAS_ASSERT_CHECKS)
	#error "JOBLET_HAS_ASSERT_CHECKS must be defined when JOBLET_ON_ASSERT_ABORT is set"
#endif

#if !defined(_WIN32) && !defined(__EMSCRIPTEN__)
	#include <cerrno>
	#include <csignal>
	#include <cstdio>
	#include <fcntl.h>
	#include <sys/resource.h>
	#include <sys/wait.h>
	#include <unistd.h>
#endif

int main()
{
	JOBLET_ASSERT(true, "passing assert must not abort");

	joblet::joblet_tree_t<4> tree(1);
	joblet::joblet_thread_context_t<4> context(tree);
	if (!context.is_valid())
		return 1;

	joblet::joblet_t joblet;
	tree.add(context, joblet, 0);
	if (tree.try_remove(context) != &joblet)
		return 2;

	context.flush();

#if !defined(_WIN32) && !defined(__EMSCRIPTEN__)
	std::fflush(nullptr);
	const pid_t pid = fork();
	if (pid < 0)
		return 3;

	if (pid == 0)
	{
		const rlimit core_limit{ 0, 0 };
		setrlimit(RLIMIT_CORE, &core_limit);

		const int dev_null = open("/dev/null", O_WRONLY);
		if (dev_null >= 0)
		{
			dup2(dev_null, STDERR_FILENO);
			close(dev_null);
		}

		JOBLET_ASSERT(false, "expected abort %d", 7);
		_exit(0);
	}

	int status = 0;
	while (waitpid(pid, &status, 0) < 0)
	{
		if (errno != EINTR)
			return 4;
	}

	if (!WIFSIGNALED(status) || WTERMSIG(status) != SIGABRT)
		return 5;
#endif

	return 0;
}
