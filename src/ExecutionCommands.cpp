// SPDX-FileCopyrightText: 2026 PS2Recomp Debug Bridge
// SPDX-License-Identifier: GPL-3.0+
//
// Pausing, resuming, stepping, and what the CPUs are doing: threads and backtraces.

#include "Commands.h"

#include "DebugTools/BiosDebugData.h"
#include "DebugTools/MIPSAnalyst.h"
#include "R5900.h"
#include "VMManager.h"

#include <chrono>
#include <cstdio>
#include <map>
#include <mutex>
#include <thread>

namespace DebugServer
{
	static constexpr int MAX_TIMEOUT_MS = 600000;

	// ------------------------------------------------------------ Why the VM stopped
	//
	// The hit counters of the breakpoints and watchpoints are remembered when the VM is resumed, to tell which ones fired
	// when it stops. Unlike CBreakPoints' "triggered" flag, this works while the Qt debugger is open too, which clears it.

	struct HitKey
	{
		BreakPointCpu cpu;
		bool watchpoint;
		u32 start;
		u32 end;
		auto operator<=>(const HitKey&) const = default;
	};
	using HitCounts = std::map<HitKey, u32>;

	static std::mutex s_hitsMutex;
	static HitCounts s_hitsAtResume;

	static HitCounts countHits()
	{
		HitCounts hits;
		for (const BreakPointCpu cpu : DEBUG_CPUS)
		{
			// Those that only log never stop the VM.
			for (const BreakPoint& bp : CBreakPoints::GetBreakpoints(cpu, false))
				if (!bp.continueOnHit)
					hits[{cpu, false, bp.addr, bp.addr}] = bp.totalHits;
			for (const MemCheck& mc : CBreakPoints::GetMemChecks(cpu))
				if (!mc.continueOnHit)
					hits[{cpu, true, mc.start, mc.end}] = mc.totalHits;
		}
		return hits;
	}

	static void writeHit(JsonWriter& j, const HitKey& key, u32 count)
	{
		j.beginObject();
		j.field("type", key.watchpoint ? "watchpoint" : "breakpoint");
		j.field("cpu", cpuName(key.cpu));
		j.field("address", Hex32{key.start});
		if (key.watchpoint)
		{
			j.field("end", Hex32{key.end});
			for (const MemCheck& mc : CBreakPoints::GetMemChecks(key.cpu))
			{
				// Only the interpreter records the access; recompiled code just counts hits.
				if (mc.start == key.start && mc.end == key.end && mc.lastSize != 0)
				{
					j.field("last_pc", Hex32{mc.lastPC});
					j.field("last_access", Hex32{mc.lastAddr});
					j.field("last_size", mc.lastSize);
				}
			}
		}
		j.field("new_hits", count);
		j.endObject();
	}

	// Writes the "stop" object. reason is used when no breakpoint or watchpoint fired.
	static void writeStop(JsonWriter& j, const char* reason)
	{
		HitCounts before;
		{
			std::lock_guard lock(s_hitsMutex);
			before = s_hitsAtResume;
		}
		const bool alive = r5900Debug.isAlive();
		const bool paused = r5900Debug.isCpuPaused();

		j.beginObject("stop");
		j.field("paused", paused);
		j.field("alive", alive);

		bool hit = false;
		j.beginArray("hits");
		for (const auto& [key, count] : countHits())
		{
			const auto it = before.find(key);
			const u32 previous = it != before.end() ? it->second : 0;
			if (count > previous)
			{
				writeHit(j, key, count - previous);
				hit = true;
			}
		}
		j.endArray();
		j.field("reason", !(alive && paused) ? "running" : hit ? "breakpoint" : reason);

		if (alive)
		{
			for (const BreakPointCpu cpu : DEBUG_CPUS)
			{
				DebugInterface* debug = debugInterface(cpu == BREAKPOINT_IOP);
				j.beginObject(cpuName(cpu));
				writeLocation(j, debug, debug->getPC());
				j.endObject();
			}
		}
		j.endObject();
	}

	// ------------------------------------------------------------ Running

	// On the CPU thread, before running the VM.
	static void prepareToRun()
	{
		{
			std::lock_guard lock(s_hitsMutex);
			s_hitsAtResume = countHits();
		}
		// Step past a breakpoint we might be sitting on, like the Qt debugger does.
		CBreakPoints::SetSkipFirst(BREAKPOINT_EE, r5900Debug.getPC());
		CBreakPoints::SetSkipFirst(BREAKPOINT_IOP, r3000Debug.getPC());
	}

	// On the CPU thread.
	static void resumeVM()
	{
		prepareToRun();
		r5900Debug.resumeCpu();
	}

	// Like DebuggerWindow::onVMPaused(), so that temporary (stepping) breakpoints don't pile up while the Qt debugger
	// isn't open.
	void cleanUpAfterStop()
	{
		CBreakPoints::ClearTemporaryBreakPoints();
		CBreakPoints::SetBreakpointTriggered(false, BREAKPOINT_IOP_AND_EE);
	}

	static bool waitForPause(int timeoutMs)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
		while (VMManager::HasValidVM() && !r5900Debug.isCpuPaused())
		{
			if (std::chrono::steady_clock::now() >= deadline)
				return false;
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		}
		return true;
	}

	static void pauseVM()
	{
		runOnCpuThread([] { r5900Debug.pauseCpu(); });
		waitForPause(2000);
	}

	// Waits for the VM to stop by itself, and leaves it running if it doesn't within timeout_ms.
	static void waitForStop(Context& c, int defaultTimeoutMs, const char* reason)
	{
		const bool stopped = waitForPause(c.req.integer("timeout_ms", defaultTimeoutMs, 0, MAX_TIMEOUT_MS));
		if (stopped)
			runOnCpuThread(cleanUpAfterStop);
		c.out.field("timed_out", !stopped);
		writeStop(c.out, reason);
	}

	// Runs until the CPU reaches target (with a temporary breakpoint), another breakpoint fires or timeout_ms expires.
	static bool runUntil(Context& c, u32 target, const char* reason)
	{
		const u32 from = c.cpu->getPC();
		runOnCpuThread([cpu = c.bpCpu, target] {
			CBreakPoints::AddBreakPoint(cpu, target, true, true, true);
			resumeVM();
		});
		const bool stopped = waitForPause(c.req.integer("timeout_ms", 10000, 1, MAX_TIMEOUT_MS));
		if (!stopped)
			pauseVM();
		runOnCpuThread(cleanUpAfterStop);

		c.out.field("from", Hex32{from});
		c.out.field("target", Hex32{target});
		c.out.field("timed_out", !stopped);
		writeStop(c.out, !stopped ? "timeout" : c.cpu->getPC() == target ? reason : "paused");
		return true;
	}

	void advanceFrames(Context& c, u32 frames)
	{
		runOnCpuThread([frames] {
			prepareToRun();
			VMManager::FrameAdvance(frames);
		});
		waitForStop(c, 30000, "frame_advance");
	}

	static bool cmdPause(Context& c)
	{
		pauseVM();
		runOnCpuThread(cleanUpAfterStop);
		writeStop(c.out, "paused");
		return true;
	}

	static bool cmdResume(Context& c)
	{
		const bool paused = c.cpu->isCpuPaused();
		if (paused)
			runOnCpuThread(resumeVM);
		c.out.field("was_running", !paused);
		return true;
	}

	static bool cmdWait(Context& c)
	{
		waitForStop(c, 10000, "paused");
		return true;
	}

	static bool cmdFrameAdvance(Context& c)
	{
		advanceFrames(c, c.req.integer("frames", 1, 1, 600));
		return true;
	}

	// Where execution goes from the PC, like DebuggerWindow::onStepInto() and onStepOver().
	static u32 nextPc(DebugInterface* cpu, bool over)
	{
		const u32 pc = cpu->getPC();
		const MIPSAnalyst::MipsOpcodeInfo info = MIPSAnalyst::GetOpcodeInfo(cpu, pc);
		if (info.isSyscall && !over)
			return info.branchTarget;
		if (!info.isBranch)
			return pc + 4;
		if (info.isConditional)
			return info.conditionMet ? info.branchTarget : pc + 8;
		return over && info.isLinkedBranch ? pc + 8 : info.branchTarget;
	}

	static bool cmdStep(Context& c)
	{
		return runUntil(c, nextPc(c.cpu, false), "step");
	}

	static bool cmdStepOver(Context& c)
	{
		return runUntil(c, nextPc(c.cpu, true), "step");
	}

	static bool cmdStepOut(Context& c)
	{
		const auto frames = currentStack(c.cpu);
		if (frames.size() < 2)
			return c.fail("could not determine the caller (stack walk found no parent frame)");
		return runUntil(c, frames[1].pc, "step");
	}

	static bool cmdRunTo(Context& c)
	{
		u32 target;
		return c.address("address", target) && runUntil(c, target, "run_to");
	}

	// ------------------------------------------------------------ Threads

	static const char* threadStatusName(ThreadStatus s)
	{
		switch (s)
		{
			case ThreadStatus::THS_RUN: return "running";
			case ThreadStatus::THS_READY: return "ready";
			case ThreadStatus::THS_WAIT: return "waiting";
			case ThreadStatus::THS_SUSPEND: return "suspended";
			case ThreadStatus::THS_WAIT_SUSPEND: return "waiting+suspended";
			case ThreadStatus::THS_DORMANT: return "dormant";
			default: return "bad";
		}
	}

	static const char* waitStateName(WaitState w)
	{
		switch (w)
		{
			case WaitState::NONE: return "none";
			case WaitState::SEMA: return "semaphore";
			case WaitState::SLEEP: return "sleep";
			case WaitState::DELAY: return "delay";
			case WaitState::EVENTFLAG: return "eventflag";
			case WaitState::MBOX: return "mailbox";
			case WaitState::VPOOL: return "vpool";
			case WaitState::FIXPOOL: return "fpool";
			default: return "unknown";
		}
	}

	static bool cmdGetThreads(Context& c)
	{
		c.out.beginArray("threads");
		for (const auto& t : c.cpu->GetThreadList())
		{
			c.out.beginObject();
			c.out.field("id", t->TID());
			c.out.field("status", threadStatusName(t->Status()));
			c.out.field("wait", waitStateName(t->Wait()));
			if (t->Wait() != WaitState::NONE)
				c.out.field("wait_id", t->WaitId());
			c.out.field("priority", t->Priority());
			c.out.field("entry", Hex32{t->EntryPoint()});
			writeFunction(c.out, "entry_function", c.cpu, t->EntryPoint(), false);
			c.out.field("pc", Hex32{t->Status() == ThreadStatus::THS_RUN ? c.cpu->getPC() : t->PC()});
			c.out.endObject();
		}
		c.out.endArray();
		return true;
	}

	static bool cmdGetModules(Context& c)
	{
		c.out.beginArray("modules");
		for (const IopMod& m : r3000Debug.GetModuleList())
		{
			char version[16];
			std::snprintf(version, sizeof(version), "%d.%d", m.version >> 8, m.version & 0xff);
			c.out.beginObject();
			c.out.field("name", m.name);
			c.out.field("version", version);
			c.out.field("text_addr", Hex32{m.text_addr});
			c.out.field("entry", Hex32{m.entry});
			c.out.field("gp", Hex32{m.gp});
			c.out.field("text_size", m.text_size);
			c.out.field("data_size", m.data_size);
			c.out.field("bss_size", m.bss_size);
			c.out.endObject();
		}
		c.out.endArray();
		return true;
	}

	std::vector<MipsStackWalk::StackFrame> currentStack(DebugInterface* cpu)
	{
		for (const auto& thread : cpu->GetThreadList())
		{
			if (thread->Status() == ThreadStatus::THS_RUN)
				return cpu->StackTrace(thread.get());
		}
		return MipsStackWalk::Walk(cpu, cpu->getPC(), cpu->getRegister(EECAT_GPR, 31)._u32[0],
			cpu->getRegister(EECAT_GPR, 29)._u32[0], 0);
	}

	static bool cmdGetBacktrace(Context& c)
	{
		std::vector<MipsStackWalk::StackFrame> frames;
		if (c.req.has("thread"))
		{
			const u32 id = static_cast<u32>(c.req.integer("thread"));
			const auto threads = c.cpu->GetThreadList();
			const auto it = std::ranges::find_if(threads, [id](const auto& t) { return t->TID() == id; });
			if (it == threads.end())
				return c.fail("no thread with id " + std::to_string(id));
			frames = c.cpu->StackTrace(it->get());
		}
		else
		{
			frames = currentStack(c.cpu);
		}

		size_t left = c.req.integer("max_frames", 32, 1, 256);
		c.out.beginArray("frames");
		for (const auto& f : frames)
		{
			// The walk ends with a sentinel frame once it runs past the thread entry.
			if (left-- == 0 || !c.cpu->isValidAddress(f.pc))
				break;
			c.out.beginObject();
			c.out.field("entry", Hex32{f.entry});
			writeFunction(c.out, "entry_function", c.cpu, f.entry, false);
			writeLocation(c.out, c.cpu, f.pc);
			c.out.field("sp", Hex32{f.sp});
			c.out.field("stack_size", f.stackSize);
			c.out.endObject();
		}
		c.out.endArray();
		return true;
	}

	// pause isn't exclusive so that it can end another client's run_to or step.
	static constexpr Command s_commands[] = {
		{"pause", cmdPause},
		{"resume", cmdResume, Needs::VM, true},
		{"wait", cmdWait},
		{"frame_advance", cmdFrameAdvance, Needs::Pause, true},
		{"step", cmdStep, Needs::Pause, true},
		{"step_over", cmdStepOver, Needs::Pause, true},
		{"step_out", cmdStepOut, Needs::Pause, true},
		{"run_to", cmdRunTo, Needs::Pause, true},
		{"get_threads", cmdGetThreads},
		{"get_modules", cmdGetModules},
		{"get_backtrace", cmdGetBacktrace},
	};
	constinit const std::span<const Command> executionCommands = s_commands;
} // namespace DebugServer
