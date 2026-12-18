// SPDX-License-Identifier: MIT
// Copyright (c) 2026 rdna3-macos contributors
// Host test of accel/nmx_flip_home.h (accel patch 0017, task 060): A is put back on HUBP0 after a flip to B never latched.
// Run: sh run.sh (it takes the header from the patch, so the test covers what is built)
//
// Gfx models RDNA3Graphics' flip state machine: a request is pending until a simulated VUPDATE latches it, and a flip is
// refused while one is pending. Phx<true> is PhxAMDFB's flip logic of patch 0017 (flipWaitLocked's timeout branch,
// flipHomeLocked, flipSetupLocked, flipHomeTick) on the header's functions; Phx<false> is patch 0014's logic as it was
// (the timeout branch asks for A while the flip is pending, then says A is front). Time is in microseconds, advanced in
// 100 us steps; the VBL tick runs once per frame and only tries the flip lock, like the thread call.
#include "nmx_flip_home.h"
#include <stdint.h>
#include <stdio.h>

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

static const long kFrame = 8333;   // 120 Hz

struct Gfx {
	uint32_t front = 0, pending = 0, request = 0;
	long delay = kFrame, left = 0;
	bool stalled = false, live = true;   // stalled: VUPDATE does not come
	long refused = 0, accepted = 0;
	bool flipTo(uint32_t idx) {
		if (!live || pending) { refused++; return false; }
		request = idx; pending = 1; left = delay; accepted++;
		return true;
	}
	void advance(long us) {
		if (!pending || stalled) return;
		left -= us;
		if (left <= 0) { front = request; pending = 0; }
	}
};

struct World {
	Gfx g;
	long now = 0, sinceFrame = 0;
	void (*tick)(void *) = nullptr;
	void *self = nullptr;
	void run(long us) {
		for (long t = 0; t < us; t += 100) {
			g.advance(100); now += 100; sinceFrame += 100;
			if (sinceFrame >= kFrame) { sinceFrame -= kFrame; if (tick) tick(self); }
		}
	}
	void frames(int n) { run((long)n * kFrame); }
};

template <bool NEW> struct Phx {
	World &w;
	const uint64_t amc = 0x1000, bmc = 0x2000;
	uint64_t req = 0x1000;
	bool frontB = false, flipOn = false, locked = false;
	nmxflip::Home home = {};
	int bufA = 0, bufB = 0, latest = 0, timeouts = 0;   // picture numbers; latest = the newest copy
	explicit Phx(World &wo) : w(wo) { w.tick = [](void *p) { ((Phx *)p)->tickOnce(); }; w.self = this; }

	bool flipWrite(uint64_t mc) { if (!w.g.flipTo(mc == bmc ? 1u : 0u)) return false; req = mc; return true; }
	bool flipPending() { return req && w.g.pending; }
	struct Dev {
		Phx *me;
		bool query(nmxflip::Query *o) {
			if (!me->w.g.live) return false;
			o->front = me->w.g.front; o->pending = me->w.g.pending; o->request_mc = me->w.g.request ? me->bmc : me->amc; o->a_mc = me->amc;
			return true;
		}
		bool writeA() { return me->flipWrite(me->amc); }
	};
	// the VBL tick: IOLockTryLock, one step
	void tickOnce() {
		if (!NEW || !home.owed || locked) return;
		locked = true; Dev d{ this }; nmxflip::homeStep(d, home, frontB); locked = false;
	}
	bool waitLocked() {   // IOLockSleepDeadline: the lock is open while waiting
		if (!flipPending()) return true;
		const long t0 = w.now;
		while (flipPending()) {
			if (w.now - t0 > 3 * kFrame) {
				timeouts++; flipOn = false;
				if (NEW) { Dev d{ this }; nmxflip::homeOwe(d, home, frontB, req, amc); }
				else { if (frontB) flipWrite(amc); frontB = false; }   // patch 0014
				return false;
			}
			locked = false; w.run(100);
		}
		return true;
	}
	bool setup() {
		locked = true;
		if (NEW && home.owed) { Dev d{ this }; if (!nmxflip::homeStep(d, home, frontB)) { locked = false; return false; } }
		locked = false;
		flipOn = true;
		return true;
	}
	void homeLocked() {   // flipEnable(0)
		locked = true; flipOn = false;
		if (NEW) {
			Dev d{ this };
			if (!nmxflip::homeOwe(d, home, frontB, req, amc))
				for (unsigned i = 0; i < 1000; i++) { w.run(100); if (nmxflip::homeStep(d, home, frontB)) break; }
		} else {
			if (frontB || (req && req != amc)) {
				for (unsigned i = 0; i < 500 && flipPending(); i++) w.run(100);
				flipWrite(amc);
				for (unsigned i = 0; i < 500 && flipPending(); i++) w.run(100);
			}
			frontB = false;
		}
		locked = false;
	}
	// one present: flipBack (wait, pick the buffer), the copy, flipCommit
	void present() {
		locked = true;
		const int pic = ++latest;
		bool copied = false;
		if (flipOn && waitLocked()) {
			locked = true;
			(frontB ? bufA : bufB) = pic; copied = true;
			if (flipWrite(frontB ? amc : bmc)) frontB = !frontB;
			else { flipOn = false; if (NEW) { Dev d{ this }; nmxflip::homeOwe(d, home, frontB, req, amc); } }
		}
		if (!copied) bufA = pic;   // flipping off: the copy goes to A
		locked = false;
	}
	int visible() const { return w.g.front ? bufB : bufA; }
};

// B requested, it latches only after `lateFrames`; the flipper gives up after three
template <bool NEW> static void timeoutThenLate(int lateFrames, int stallFrames, int &front, bool &frozen, long long &tries, long long &done, int &owed)
{
	World w; Phx<NEW> p(w);
	CHECK(p.setup());
	p.present();                                   // copy into B, flip to B at once ...
	w.frames(1);
	CHECK(w.g.front == 1);                         // ... latched: B is front
	w.g.delay = lateFrames * kFrame;
	p.present();                                   // copy into A, flip to A: late
	CHECK(p.frontB == false && w.g.pending);
	p.present();                                   // waits three frames, gives up
	CHECK(p.timeouts == 1 && !p.flipOn);
	w.g.delay = kFrame;
	w.g.stalled = stallFrames > 0;
	if (stallFrames > 0) { w.frames(stallFrames); CHECK(NEW ? p.home.owed == 1 : true); w.g.stalled = false; }
	w.frames(30);
	p.present();                                   // copies go to A now
	w.frames(30);
	front = (int)w.g.front; frozen = p.visible() != p.latest; tries = p.home.tries; done = p.home.done; owed = p.home.owed;
}

// request B pending and not latching: the case of the defect (B is the pending request)
template <bool NEW> static void bPendingLate(long delayFrames, long stallFrames, int &front, bool &frozen, long long &tries, long long &done, int &owed, int &frontB)
{
	World w; Phx<NEW> p(w);
	CHECK(p.setup());
	w.g.delay = delayFrames * kFrame;
	p.present();                                   // copy into B, flip to B: late
	CHECK(p.frontB && w.g.pending && w.g.front == 0);
	p.present();                                   // waits three frames: timeout with B pending
	CHECK(p.timeouts == 1 && !p.flipOn);
	CHECK(!NEW || p.home.owed == 1);
	CHECK(!NEW || p.frontB);                       // not pretending A is front
	w.g.delay = kFrame;
	if (stallFrames) { w.g.stalled = true; w.frames((int)stallFrames); if (NEW) CHECK(p.home.owed == 1 && p.home.tries == 0); w.g.stalled = false; }
	w.frames(40);
	p.present();                                   // the copy goes to A
	w.frames(10);
	front = (int)w.g.front; frozen = p.visible() != p.latest; tries = p.home.tries; done = p.home.done; owed = p.home.owed; frontB = p.frontB;
}

int main()
{
	int front, owed, fb; bool frozen; long long tries, done;

	// (a) timeout with B pending that latches later: the tick homes to A
	bPendingLate<true>(5, 0, front, frozen, tries, done, owed, fb);
	CHECK(front == 0 && !frozen && owed == 0 && done == 1 && tries >= 1 && !fb);
	printf("(a) new: front %s, picture %s, home tries %lld done %lld\n", front ? "B" : "A", frozen ? "FROZEN" : "current", tries, done);

	// (b) VUPDATE stopped for 40 frames, then it resumes
	bPendingLate<true>(5, 40, front, frozen, tries, done, owed, fb);
	CHECK(front == 0 && !frozen && owed == 0 && done == 1);
	printf("(b) new: front %s, picture %s, home tries %lld done %lld\n", front ? "B" : "A", frozen ? "FROZEN" : "current", tries, done);

	// (c) patch 0014's logic: the same run freezes on B, and no one is coming for A
	bPendingLate<false>(5, 0, front, frozen, tries, done, owed, fb);
	CHECK(front == 1 && frozen);
	printf("(c) old 0014 logic: front %s, picture %s (the defect, reproduced)\n", front ? "B" : "A", frozen ? "FROZEN" : "current");
	bPendingLate<false>(5, 40, front, frozen, tries, done, owed, fb);
	CHECK(front == 1 && frozen);

	// B latched in time for the timeout: A is asked for at once, no wait for the tick
	timeoutThenLate<true>(5, 0, front, frozen, tries, done, owed);
	CHECK(front == 0 && !frozen && owed == 0);
	timeoutThenLate<false>(5, 0, front, frozen, tries, done, owed);   // old logic with A pending: A latches by itself, no defect
	CHECK(front == 0);

	// (d) normal flipping A/B/A is unchanged: no timeout, nothing owed, no extra flips
	for (int k = 0; k < 2; k++) {
		World w; Phx<true> p(w); Phx<false> q(w);
		if (k) { w.tick = [](void *x) { ((Phx<false> *)x)->tickOnce(); }; w.self = &q; }
		auto run = [&](auto &x) {
			CHECK(x.setup());
			int seq[6]; uint32_t fr[6];
			for (int i = 0; i < 6; i++) { x.present(); w.frames(1); seq[i] = x.latest; fr[i] = w.g.front; }
			for (int i = 0; i < 6; i++) { CHECK(fr[i] == (uint32_t)((i + 1) & 1)); CHECK(x.visible() == x.latest || i < 5); (void)seq[i]; }
			CHECK(x.visible() == x.latest);
			CHECK(x.timeouts == 0 && x.home.owed == 0 && x.home.tries == 0 && x.home.done == 0);
			CHECK(w.g.accepted == 6 && w.g.refused == 0);
			x.homeLocked();                        // flipping off: A back (one flip), then nothing owed
			CHECK(w.g.front == 0 && x.frontB == false && x.home.owed == 0);
		};
		if (k) run(q); else run(p);
	}

	// (e) flipping on again is refused while A is owed, and allowed once A is back
	{
		World w; Phx<true> p(w);
		CHECK(p.setup());
		w.g.delay = 5 * kFrame; p.present(); p.present();
		CHECK(p.home.owed == 1 && !p.flipOn);
		CHECK(!p.setup() && !p.flipOn);            // B still pending
		w.frames(6);                               // B latches ... the tick asks for A
		CHECK(!p.setup() || p.home.owed == 0);     // (a step in setup may finish it)
		w.g.delay = kFrame;
		w.frames(10);
		CHECK(p.home.owed == 0 && w.g.front == 0);
		CHECK(p.setup() && p.flipOn);
	}

	// (f) flipEnable(0) while VUPDATE is stopped: owed, fFrontB true (the truth), finished by the tick
	{
		World w; Phx<true> p(w);
		CHECK(p.setup());
		w.g.stalled = true; p.present();                          // flip to B, never latches
		CHECK(p.frontB && w.g.pending);
		p.homeLocked();                                            // 100 ms of waiting
		CHECK(p.home.owed == 1 && p.frontB);
		w.g.stalled = false; w.frames(4);
		CHECK(p.home.owed == 0 && w.g.front == 0 && !p.frontB && p.home.done == 1);
	}
	{
		World w; Phx<true> p(w);                                   // B front, nothing pending, then off: home inside the call
		CHECK(p.setup()); p.present(); w.frames(1); CHECK(w.g.front == 1);
		p.homeLocked();
		CHECK(w.g.front == 0 && p.home.owed == 0 && p.home.done == 1 && !p.frontB);
	}
	{
		World w; Phx<true> p(w);                                   // a flip to A refused for good: still owed, no false "done"
		CHECK(p.setup()); p.present(); w.frames(1);
		w.g.stalled = true; w.g.pending = 1; w.g.request = 1;     // B request that never latches
		p.homeLocked();
		CHECK(p.home.owed == 1 && p.home.done == 0 && p.frontB);
	}

	// (g) RDNA3Graphics gone: nothing can be owed forever
	{
		World w; Phx<true> p(w);
		CHECK(p.setup());
		w.g.delay = 5 * kFrame; p.present(); p.present();
		CHECK(p.home.owed == 1);
		w.g.live = false; w.frames(2);
		CHECK(p.home.owed == 0 && !p.frontB);
	}

	printf("test_flip_home: %d checks, %d failed\n", checks, fails);
	return fails != 0;
}
