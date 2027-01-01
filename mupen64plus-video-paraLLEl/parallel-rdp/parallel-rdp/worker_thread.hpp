/* Copyright (c) 2020 Themaister
 *
 * Permission is hereby granted, free of charge, to any person obtaining
 * a copy of this software and associated documentation files (the
 * "Software"), to deal in the Software without restriction, including
 * without limitation the rights to use, copy, modify, merge, publish,
 * distribute, sublicense, and/or sell copies of the Software, and to
 * permit persons to whom the Software is furnished to do so, subject to
 * the following conditions:
 *
 * The above copyright notice and this permission notice shall be
 * included in all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
 * EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
 * IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY
 * CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,
 * TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE
 * SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 */

#pragma once

#include <algorithm>
#include <deque>
#include <mutex>
#include <thread>
#include <condition_variable>
#include <utility>
#include "thread_id.hpp"
#include "../../joey/thread_name.h"

#ifdef PARALLEL_RDP_SHADER_DIR
#include "global_managers.hpp"
#endif

namespace RDP
{
template <typename T, typename Executor>
class WorkerThread
{
public:
	explicit WorkerThread(
#ifdef PARALLEL_RDP_SHADER_DIR
			Granite::Global::GlobalManagersHandle globals,
#endif
			Executor exec, bool start = true) // start false: no thread, for a processor that never pushes
		: executor(std::move(exec))
#ifdef PARALLEL_RDP_SHADER_DIR
		, handles(std::move(globals))
#endif
	{
		if (start)
			thr = std::thread(&WorkerThread::main_loop, this);
	}

	~WorkerThread()
	{
		if (thr.joinable())
		{
			{
				std::lock_guard<std::mutex> holder{to_thread_mutex};
				paused = false;
				work_queue.push_back({});
				to_thread_cond.notify_one();
			}
			thr.join();
		}
	}

	// Stop taking jobs between frames without waiting for the one in hand. The owner
	// polls until all consumers have finished, or resumes if the choice is cancelled.
	bool pause(bool hold)
	{
		size_t target;
		{
			std::lock_guard<std::mutex> holder{to_thread_mutex};
			paused = hold;
			if (!hold)
			{
				to_thread_cond.notify_one();
				return true;
			}
			target = taken;
		}
		std::lock_guard<std::mutex> holder{to_main_mutex};
		return completed == target;
	}

	template <typename Cond>
	void wait(Cond &&cond)
	{
		std::unique_lock<std::mutex> holder{to_main_mutex};
		to_main_cond.wait(holder, std::forward<Cond>(cond));
	}

	// Joey64: wait at most [timeout]; true when [cond] held (wait_pipelines_ahead's bound).
	template <typename Duration, typename Cond>
	bool wait_for(Duration timeout, Cond &&cond)
	{
		std::unique_lock<std::mutex> holder{to_main_mutex};
		return to_main_cond.wait_for(holder, timeout, std::forward<Cond>(cond));
	}

	void push(T &&t)
	{
		std::lock_guard<std::mutex> holder{to_thread_mutex};
		work_queue.push_back(std::move(t));
		to_thread_cond.notify_one();
	}

	// Joey64: ahead of everything queued (a variant a draw asked for, ahead of the prewarm list).
	void push_front(T &&t)
	{
		std::lock_guard<std::mutex> holder{to_thread_mutex};
		if (reused)
			work_queue.insert(work_queue.begin() + reused, std::move(t));
		else
			work_queue.push_front(std::move(t));
		to_thread_cond.notify_one();
	}

	// A second draw asks for this variant. Keep a FIFO prefix in order of first reuse.
	// No new job, no wake or change to the completion target. A worker may already
	// have taken it. Both consumers remove from the same end under this lock.
	template <typename Match>
	void promote(Match matches)
	{
		std::lock_guard<std::mutex> holder{to_thread_mutex};
		for (auto it = work_queue.begin(); it != work_queue.end(); ++it)
			if (matches(*it))
			{
				auto next = work_queue.begin() + reused;
				if (it >= next)
				{
					std::rotate(next, it, it + 1);
					++reused;
				}
				return;
			}
	}

	// Joey64 (2026-12-08, the Preparing graphics wait): another thread takes queued work too, the same work the worker
	// does, until the queue is empty (or holds only the stop marker) or [stop] holds. Returns how many it did.
	template <typename Stop>
	unsigned help(Stop &&stop, size_t keep = 0) // keep: the last ones pushed, left to the worker
	{
		Util::register_thread_index(0);
		unsigned n = 0;
		while (!stop())
		{
			T value;
			{
				std::lock_guard<std::mutex> holder{to_thread_mutex};
				if (paused || work_queue.size() <= keep || executor.is_sentinel(work_queue.front()))
					break;
				value = std::move(work_queue.front());
				work_queue.pop_front();
				++taken;
				if (reused)
					--reused;
			}
			executor.perform_work(value);
			std::lock_guard<std::mutex> holder{to_main_mutex};
			++completed;
			executor.notify_work_locked(value);
			to_main_cond.notify_all();
			n++;
		}
		return n;
	}

private:
	std::thread thr;
	std::mutex to_thread_mutex;
	std::condition_variable to_thread_cond;
	std::mutex to_main_mutex;
	std::condition_variable to_main_cond;
	std::deque<T> work_queue;
	size_t reused = 0;
	bool paused = false;
	size_t taken = 0;     // under to_thread_mutex
	size_t completed = 0; // under to_main_mutex
	Executor executor;

#ifdef PARALLEL_RDP_SHADER_DIR
	Granite::Global::GlobalManagersHandle handles;
#endif

	void main_loop()
	{
		joey_name_thread(Executor::joey_thread_name);
#ifdef PARALLEL_RDP_SHADER_DIR
		Granite::Global::set_thread_context(*handles);
		handles.reset();
#endif

		// Avoid benign errors in logging.
		// This thread never actually needs the thread ID.
		Util::register_thread_index(0);

		for (;;)
		{
			T value;

			{
				std::unique_lock<std::mutex> holder{to_thread_mutex};
				to_thread_cond.wait(holder, [this]() { return !paused && !work_queue.empty(); });
				value = std::move(work_queue.front());
				work_queue.pop_front();
				++taken;
				if (reused)
					--reused;
			}

			if (executor.is_sentinel(value))
				break;

			executor.perform_work(value);
			std::lock_guard<std::mutex> holder{to_main_mutex};
			++completed;
			executor.notify_work_locked(value);
			to_main_cond.notify_one();
		}
	}
};
}