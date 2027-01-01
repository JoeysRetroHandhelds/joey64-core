// build_parts_test.cpp: build_parts.h. Run by build_parts_test.sh.
#include "../build_parts.h"
#include <stdio.h>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

static int bad = 0, checks = 0;
#define CHECK(c) do { checks++; if (!(c)) { bad++; printf("line %d: %s\n", __LINE__, #c); } } while (0)
using RDP::BuildParts;

int main()
{
	BuildParts none;
	CHECK(none.enough() && none.ready() && none.all());

	// one thread stays at the first, another does all that follow
	BuildParts p;
	for (uint64_t h = 1; h <= 10; h++)
		p.add(h, h <= 3 ? BuildParts::Known : h <= 6 ? BuildParts::Seen : BuildParts::Rest);
	CHECK(p.known(1) && p.known(3) && !p.known(4) && !p.known(99));
	for (uint64_t h = 2; h <= 10; h++)
	{
		p.done(h);
		CHECK(!p.enough() && !p.ready() && !p.all());
	}
	p.done(1);
	CHECK(p.enough() && p.ready() && p.all());

	// the same at one of the play's own
	BuildParts q;
	for (uint64_t h = 1; h <= 4; h++)
		q.add(h, h == 1 ? BuildParts::Known : h == 2 ? BuildParts::Seen : BuildParts::Rest);
	q.done(3);
	q.done(1);
	CHECK(q.enough() && !q.ready());
	q.done(4);
	q.done(77); // not of the list
	CHECK(!q.ready() && !q.all());
	q.done(2);
	CHECK(q.all());

	// needed ones in, the rest still to come
	BuildParts r;
	r.add(5, BuildParts::Known);
	r.add(5, BuildParts::Rest);
	r.add(6, BuildParts::Rest);
	r.done(5);
	CHECK(!r.enough());
	r.done(5);
	CHECK(r.ready() && !r.all());

	// two threads off one queue, the first job held back until the other thread has done the rest
	for (int round = 0; round < 50; round++)
	{
		BuildParts t;
		std::deque<uint64_t> queue;
		for (uint64_t h = 0; h < 200; h++)
		{
			t.add(h, h < 20 ? BuildParts::Known : h < 120 ? BuildParts::Seen : BuildParts::Rest);
			queue.push_back(h);
		}
		std::mutex lock;
		std::atomic<unsigned> others{0};
		std::atomic<bool> early{false};
		auto work = [&] {
			for (;;)
			{
				uint64_t h;
				{
					std::lock_guard<std::mutex> holder{lock};
					if (queue.empty())
						return;
					h = queue.front();
					queue.pop_front();
				}
				if (h == 0)
				{
					while (others.load() < 199)
						std::this_thread::yield();
					early = early || t.enough() || t.ready();
				}
				t.done(h);
				if (h)
					others++;
			}
		};
		std::thread a(work), b(work);
		a.join();
		b.join();
		CHECK(!early && t.all());
	}
	printf("%d checks, %d failed\n", checks, bad);
	return bad != 0;
}
