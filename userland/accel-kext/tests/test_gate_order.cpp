// SPDX-License-Identifier: MIT
// Copyright (c) 2026 rdna3-macos contributors
// Host test of accel/nmx_gate_order.h (accel patch 0016, task 056): a mode change sent in IOGraphics' lock order.
// Run: sh run.sh (it takes the header from the patch, so the test covers what is built)
//
// Three recursive locks stand for the kernel's: SYS (IOGraphics' system work-loop gate), CTL (the framebuffer
// controller's gate) and ACC (the accelerator's recursive lock). Every acquisition is recorded as edges "held -> taken";
// a cycle in that graph is a lock-order inversion, whether or not the threads happened to meet. Waits are bounded, so a
// deadlock is a timeout here, not a hang.
#include "nmx_gate_order.h"
#include <atomic>
#include <chrono>
#include <mutex>
#include <stdio.h>
#include <string>
#include <thread>
#include <vector>

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

enum { SYS, CTL, ACC, NLOCK };
static const char *const kName[NLOCK] = { "SYS", "CTL", "ACC" };
static std::atomic<bool> gEdge[NLOCK][NLOCK];
static thread_local std::vector<int> tHeld;
static thread_local std::vector<std::string> *tLog;

struct Gate {
	int id;
	std::recursive_timed_mutex m;
	std::atomic<int> timeouts{ 0 };
	explicit Gate(int i) : id(i) {}
	bool lock(std::chrono::milliseconds wait) {
		bool again = false;   // taking a recursive lock this thread already holds cannot wait: no edge
		for (int h : tHeld) again |= h == id;
		if (!again) for (int h : tHeld) gEdge[h][id] = true;
		if (!m.try_lock_for(wait)) { timeouts++; return false; }
		tHeld.push_back(id);
		if (tLog) tLog->push_back(std::string("close ") + kName[id]);
		return true;
	}
	void unlock() {
		for (size_t i = tHeld.size(); i-- > 0;) if (tHeld[i] == id) { tHeld.erase(tHeld.begin() + (long)i); break; }
		if (tLog) tLog->push_back(std::string("open ") + kName[id]);
		m.unlock();
	}
	// what nmxInFramebufferGates calls, like IOWorkLoop::runAction: the gate closed around f (the kernel waits without limit)
	template <class F> void run(F &f) {
		while (!lock(std::chrono::milliseconds(2000))) {}
		f();
		unlock();
	}
};

static bool cycle()
{
	for (int a = 0; a < NLOCK; a++)
		for (int b = 0; b < NLOCK; b++)
			if (a != b && gEdge[a][b] && gEdge[b][a]) return true;
	for (int a = 0; a < NLOCK; a++)
		for (int b = 0; b < NLOCK; b++)
			for (int c = 0; c < NLOCK; c++)
				if (a != b && b != c && a != c && gEdge[a][b] && gEdge[b][c] && gEdge[c][a]) return true;
	return false;
}
static void clearEdges() { for (auto &r : gEdge) for (auto &e : r) e = false; }

// WindowServer: extSetAttribute closes SYS and CTL, the pipe's display_change_handler takes ACC
static bool wsOnce(Gate &sys, Gate &ctl, Gate &acc, std::chrono::milliseconds wait)
{
	bool ok = false;
	if (sys.lock(wait)) {
		if (ctl.lock(wait)) {
			if (acc.lock(wait)) { ok = true; acc.unlock(); }
			ctl.unlock();
		}
		sys.unlock();
	}
	return ok;
}
// display_mode_did_change: ACC, then (getAttributeExt) CTL again
static bool modeChangeBody(Gate &ctl, Gate &acc, std::chrono::milliseconds wait)
{
	bool ok = false;
	if (acc.lock(wait)) {
		if (ctl.lock(wait)) { ok = true; ctl.unlock(); }
		acc.unlock();
	}
	return ok;
}

static void testOrder()
{
	Gate sys(SYS), ctl(CTL), acc(ACC);
	std::vector<std::string> log;
	tLog = &log;
	bool ran = false;
	auto fn = [&] { ran = true; CHECK(tHeld.size() == 2 && tHeld[0] == SYS && tHeld[1] == CTL); };
	nmxInFramebufferGates(&sys, &ctl, fn);
	tLog = nullptr;
	CHECK(ran);
	CHECK((log == std::vector<std::string>{ "close SYS", "close CTL", "open CTL", "open SYS" }));
	CHECK(tHeld.empty());
}

static void testNullAndSame()
{
	Gate sys(SYS), ctl(CTL);
	std::vector<std::string> log;
	tLog = &log;
	int ran = 0;
	auto fn = [&] { ran++; };
	nmxInFramebufferGates<Gate>(nullptr, nullptr, fn);   // no framebuffer (headless): fn runs, nothing is closed
	CHECK(ran == 1 && log.empty());
	nmxInFramebufferGates<Gate>(nullptr, &ctl, fn);
	CHECK(ran == 2 && (log == std::vector<std::string>{ "close CTL", "open CTL" }));
	log.clear();
	nmxInFramebufferGates<Gate>(&sys, nullptr, fn);
	CHECK(ran == 3 && (log == std::vector<std::string>{ "close SYS", "open SYS" }));
	log.clear();
	nmxInFramebufferGates(&sys, &sys, fn);   // the same gate twice is closed once
	CHECK(ran == 4 && (log == std::vector<std::string>{ "close SYS", "open SYS" }));
	tLog = nullptr;
	CHECK(tHeld.empty());
}

static void testNested()   // deliverModeChange calls wireFramebufferVBL, both in the gates
{
	Gate sys(SYS), ctl(CTL);
	int depth = 0;
	auto inner = [&] { depth++; CHECK(tHeld.size() == 4); };
	auto outer = [&] { nmxInFramebufferGates(&sys, &ctl, inner); };
	nmxInFramebufferGates(&sys, &ctl, outer);
	CHECK(depth == 1 && tHeld.empty());
	CHECK(sys.m.try_lock()); sys.m.unlock();   // fully open again
	CHECK(ctl.m.try_lock()); ctl.m.unlock();
}

// the fixed arm against WindowServer: no timeouts and no inversion
static void testStress(int rounds)
{
	clearEdges();
	Gate sys(SYS), ctl(CTL), acc(ACC);
	std::atomic<int> wsOk{ 0 }, armOk{ 0 };
	const auto wait = std::chrono::milliseconds(2000);
	std::thread ws([&] { for (int i = 0; i < rounds; i++) wsOk += wsOnce(sys, ctl, acc, wait); });
	std::thread arm([&] {
		for (int i = 0; i < rounds; i++) {
			bool ok = false;
			auto body = [&] { ok = modeChangeBody(ctl, acc, wait); };
			nmxInFramebufferGates(&sys, &ctl, body);
			armOk += ok;
		}
	});
	ws.join(); arm.join();
	printf("fixed order: %d + %d rounds, timeouts SYS %d CTL %d ACC %d, inversion %s\n", wsOk.load(), armOk.load(),
	       sys.timeouts.load(), ctl.timeouts.load(), acc.timeouts.load(), cycle() ? "YES" : "no");
	CHECK(wsOk == rounds && armOk == rounds);
	CHECK(sys.timeouts + ctl.timeouts + acc.timeouts == 0);
	CHECK(!cycle());
}

// negative control, the old arm (ACC, then CTL) against WindowServer: the checker must see the inversion, and with the
// two threads running together they also time out on each other (each round backs off, so the test does not hang)
static void testOldOrderIsCaught(int rounds)
{
	clearEdges();
	Gate sys(SYS), ctl(CTL), acc(ACC);
	std::atomic<int> stuck{ 0 };
	const auto wait = std::chrono::milliseconds(20);
	std::atomic<bool> go{ false };
	std::thread ws([&] {
		while (!go) {}
		for (int i = 0; i < rounds; i++) {
			if (sys.lock(wait)) {
				if (ctl.lock(wait)) {
					std::this_thread::sleep_for(std::chrono::microseconds(200));   // WindowServer inside its update
					if (acc.lock(wait)) acc.unlock(); else stuck++;
					ctl.unlock();
				}
				sys.unlock();
			}
		}
	});
	std::thread arm([&] {
		while (!go) {}
		for (int i = 0; i < rounds; i++) {
			if (acc.lock(wait)) {
				std::this_thread::sleep_for(std::chrono::microseconds(200));   // display_mode_will_change before the pipes
				if (ctl.lock(wait)) ctl.unlock(); else stuck++;
				acc.unlock();
			}
		}
	});
	go = true;
	ws.join(); arm.join();
	printf("old order (control): inversion %s, %d waits timed out\n", cycle() ? "YES" : "no", stuck.load());
	CHECK(cycle());
	CHECK(stuck > 0);
}

int main(int argc, char **argv)
{
	const int rounds = argc > 1 ? atoi(argv[1]) : 20000;
	testOrder();
	testNullAndSame();
	testNested();
	testStress(rounds);
	testOldOrderIsCaught(200);
	printf("%s: %d checks, %d failed\n", fails ? "FAIL" : "PASS", checks, fails);
	return fails != 0;
}
