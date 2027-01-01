// Run from the video plugin directory with the worker and a second consumer:
// g++ -std=c++14 -pthread -Iparallel-rdp/util test/worker_pause_test.cpp -o worker_pause_test && ./worker_pause_test
#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <chrono>
#include <cstdio>
#include <future>
#include "../parallel-rdp/parallel-rdp/worker_thread.hpp"

#define CHECK(c) do { if (!(c)) { std::fprintf(stderr, "Failed at line %d: %s\n", __LINE__, #c); std::abort(); } } while (0)

namespace Util
{
void register_thread_index(unsigned) {}
}

struct Job
{
	std::atomic<unsigned> started{0}, done{0};
	std::promise<void> resume;
	std::shared_future<void> ready = resume.get_future().share();
};

struct Executor
{
	static constexpr const char *joey_thread_name = "test-worker";
	Job *job;

	bool is_sentinel(int value) const { return value == 0; }
	void perform_work(int value)
	{
		++job->started;
		if (value == 1)
			job->ready.wait();
	}
	void notify_work_locked(int) { ++job->done; }
};

int main()
{
	using namespace std::chrono;
	using Worker = RDP::WorkerThread<int, Executor>;
	for (int i = 0; i < 100; ++i)
	{
		Job job;
		{
			Worker worker(Executor{&job});
			worker.push(1);
			worker.push(1);
			auto helper = std::async(std::launch::async, [&] { return worker.help([] { return false; }); });
			const auto until = steady_clock::now() + seconds(5);
			while (job.started != 2 && steady_clock::now() < until)
				std::this_thread::yield();
			CHECK(job.started == 2);
			CHECK(!worker.pause(true));
			worker.push(2);
			job.resume.set_value();
			CHECK(worker.wait_for(seconds(5), [&] { return job.done >= 2; }));
			CHECK(helper.get() == 1);
			CHECK(worker.pause(true));
			CHECK(job.started == 2);
			CHECK(worker.help([] { return false; }) == 0);
			// Cancel the switch or destroy the paused worker with a job still queued.
			if (i & 1)
			{
				CHECK(worker.pause(false));
				CHECK(worker.wait_for(seconds(5), [&] { return job.done == 3; }));
			}
		}
		CHECK(job.done == 3);
	}
	std::puts("worker_pause: ok");
}
