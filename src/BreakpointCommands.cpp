// SPDX-FileCopyrightText: 2026 PS2Recomp Debug Bridge
// SPDX-License-Identifier: GPL-3.0+
//
// Breakpoints, watchpoints (PCSX2's memchecks) and the log of their hits.

#include "Commands.h"
#include "DebugServer.h"

#include "R5900.h"

#include <deque>
#include <map>
#include <mutex>
#include <tuple>

namespace DebugServer
{
	// ------------------------------------------------------------ Log

	struct LogEntry
	{
		bool iop;
		u32 pc;
		u64 cycle; // of the EE, also for IOP hits
		std::string message;
		std::vector<u32> callers;
	};

	static constexpr size_t MAX_LOG_ENTRIES = 100000;

	static std::mutex s_logMutex; // for all of these
	static std::deque<LogEntry> s_log;
	static u64 s_logDropped = 0;
	// How many callers to record, by CPU, whether it is a watchpoint, and (start) address
	static std::map<std::tuple<BreakPointCpu, bool, u32>, int> s_callersToLog;

	static void setCallersToLog(BreakPointCpu cpu, bool watchpoint, u32 address, int count)
	{
		std::lock_guard lock(s_logMutex);
		if (count > 0)
			s_callersToLog[{cpu, watchpoint, address}] = count;
		else
			s_callersToLog.erase({cpu, watchpoint, address});
	}

	static std::vector<u32> currentCallers(DebugInterface* cpu, size_t max)
	{
		std::vector<u32> callers;
		// Frame 0 is the breakpoint or the accessing instruction, and the others are return addresses.
		const auto stack = currentStack(cpu);
		for (size_t i = 1; i < stack.size() && callers.size() < max && cpu->isValidAddress(stack[i].pc); i++)
			callers.push_back(stack[i].pc);
		return callers;
	}

	void OnInstrumentationLog(bool iop, std::string_view message, u32 address, bool watchpoint)
	{
		DebugInterface* cpu = debugInterface(iop);
		LogEntry entry{iop, cpu->getPC(), cpuRegs.cycle, std::string(message), {}};
		int callers = 0;
		{
			std::lock_guard lock(s_logMutex);
			const auto it = s_callersToLog.find({iop ? BREAKPOINT_IOP : BREAKPOINT_EE, watchpoint, address});
			if (it != s_callersToLog.end())
				callers = it->second;
		}
		if (callers > 0)
			entry.callers = currentCallers(cpu, callers);

		std::lock_guard lock(s_logMutex);
		s_log.push_back(std::move(entry));
		if (s_log.size() > MAX_LOG_ENTRIES)
		{
			s_log.pop_front();
			s_logDropped++;
		}
	}

	static void writeLogLocation(JsonWriter& j, const char* key, DebugInterface* cpu, u32 pc)
	{
		j.beginObject(key);
		j.field("pc", Hex32{pc});
		writeFunction(j, "function", cpu, pc, true, true);
		j.endObject();
	}

	// The hits, oldest first, or with "summarize" the distinct ones (but for the cycle) with their counts, most frequent
	// first.
	static bool cmdGetLog(Context& c)
	{
		const size_t max = c.req.integer("max", 1000, 0, MAX_LOG_ENTRIES);
		const bool summarize = c.req.boolean("summarize");

		std::deque<LogEntry> log;
		u64 dropped;
		{
			std::lock_guard lock(s_logMutex);
			dropped = s_logDropped;
			if (c.req.boolean("clear"))
			{
				log.swap(s_log);
				s_logDropped = 0;
			}
			else
			{
				log = s_log;
			}
		}

		std::vector<std::pair<const LogEntry*, u64>> groups;
		if (summarize)
		{
			std::map<std::tuple<bool, u32, std::string_view, const std::vector<u32>&>, size_t> index;
			for (const LogEntry& e : log)
			{
				const auto [it, inserted] = index.try_emplace({e.iop, e.pc, e.message, e.callers}, groups.size());
				if (inserted)
					groups.push_back({&e, 0});
				groups[it->second].second++;
			}
			std::ranges::stable_sort(groups, std::greater(), &std::pair<const LogEntry*, u64>::second);
		}
		else
		{
			for (const LogEntry& e : log)
				groups.push_back({&e, 1});
		}

		c.out.field("total", log.size());
		c.out.field("dropped", dropped);
		if (summarize)
			c.out.field("distinct", groups.size());
		groups.resize(std::min(groups.size(), max));
		c.out.beginArray(summarize ? "groups" : "entries");
		for (const auto& [e, count] : groups)
		{
			DebugInterface* cpu = debugInterface(e->iop);
			c.out.beginObject();
			if (summarize)
				c.out.field("count", count);
			else
				c.out.field("cycle", e->cycle);
			c.out.field("cpu", e->iop ? "iop" : "ee");
			writeLogLocation(c.out, "location", cpu, e->pc);
			c.out.field("message", e->message);
			if (!e->callers.empty())
			{
				c.out.beginArray("callers");
				for (const u32 pc : e->callers)
					writeLogLocation(c.out, nullptr, cpu, pc);
				c.out.endArray();
			}
			c.out.endObject();
		}
		c.out.endArray();
		return true;
	}

	// ------------------------------------------------------------ Breakpoints and watchpoints

	// The parameters that both have
	struct HitOptions
	{
		std::optional<BreakPointCond> condition;
		std::string description;
		u32 maxHits;
		bool log; // with action log or both
		bool stop; // with action break or both
		std::string logFormat;
		int callersToLog;

		bool parse(Context& c)
		{
			if (const std::string expression = c.req.str("condition"); !expression.empty())
			{
				condition.emplace();
				condition->debug = c.cpu;
				condition->expressionString = expression;
				std::string error;
				if (!c.cpu->initExpression(expression.c_str(), condition->expression, error))
					return c.fail("invalid condition '" + expression + "': " + error);
			}

			const std::string action = c.req.str("action", "break");
			if (action != "break" && action != "log" && action != "both")
				return c.fail("'action' must be break, log or both");
			log = action != "break";
			stop = action != "log";
			logFormat = c.req.str("log_format");
			std::string error;
			if (log && !logFormat.empty() && !ValidateInstrumentationLogFormat(*c.cpu, logFormat, error))
				return c.fail("invalid log_format: " + error);
			callersToLog = log ? c.req.integer("backtrace", 0, 0, 32) : 0;

			description = c.req.str("description");
			maxHits = static_cast<u32>(c.req.integer("max_hits"));
			return true;
		}
	};

	// The fields that both have
	static void writeCommonFields(JsonWriter& j, const auto& b)
	{
		if (b.hasCond)
			j.field("condition", b.cond.expressionString);
		if (!b.description.empty())
			j.field("description", b.description);
		j.field("hits", b.totalHits);
		if (b.maxHits)
			j.field("max_hits", b.maxHits);
		if (b.instrumentationEnabled)
			j.field("action", b.continueOnHit ? "log" : "both");
	}

	static bool cmdSetBreakpoint(Context& c)
	{
		u32 address;
		HitOptions options;
		if (!c.address("address", address) || !options.parse(c))
			return false;
		const bool enabled = c.req.boolean("enabled", true);
		const bool temporary = c.req.boolean("temporary");
		setCallersToLog(c.bpCpu, false, address, options.callersToLog);

		runOnCpuThread([&, cpu = c.bpCpu] {
			// Replace an existing one, so that its options don't linger.
			if (!temporary)
				CBreakPoints::RemoveBreakPoint(cpu, address);
			CBreakPoints::AddBreakPoint(cpu, address, temporary, enabled);
			if (temporary)
				return;
			if (options.condition)
				CBreakPoints::ChangeBreakPointAddCond(cpu, address, *options.condition);
			if (!options.description.empty())
				CBreakPoints::ChangeBreakPointDescription(cpu, address, options.description);
			if (options.maxHits)
				CBreakPoints::ChangeBreakPointMaxHits(cpu, address, options.maxHits);
			if (options.log)
				CBreakPoints::ChangeBreakPointInstrumentation(cpu, address, true, options.logFormat, !options.stop);
		});
		c.out.field("address", Hex32{address});
		writeFunction(c.out, "function", c.cpu, address, true);
		return true;
	}

	static bool findBreakpoint(Context& c, u32& address)
	{
		if (!c.address("address", address))
			return false;
		return CBreakPoints::IsAddressBreakPoint(c.bpCpu, address, nullptr) || c.fail("no breakpoint at that address");
	}

	static bool cmdRemoveBreakpoint(Context& c)
	{
		u32 address;
		if (!findBreakpoint(c, address))
			return false;
		setCallersToLog(c.bpCpu, false, address, 0);
		runOnCpuThread([cpu = c.bpCpu, address] { CBreakPoints::RemoveBreakPoint(cpu, address); });
		c.out.field("address", Hex32{address});
		return true;
	}

	static bool cmdEnableBreakpoint(Context& c)
	{
		u32 address;
		if (!findBreakpoint(c, address))
			return false;
		const bool enabled = c.req.boolean("enabled", true);
		runOnCpuThread([cpu = c.bpCpu, address, enabled] { CBreakPoints::ChangeBreakPoint(cpu, address, enabled); });
		c.out.field("address", Hex32{address});
		c.out.field("enabled", enabled);
		return true;
	}

	static bool parseWatchpointRange(Context& c, u32& start, u32& end)
	{
		if (!c.address("address", start))
			return false;
		if (c.req.has("end"))
			return c.address("end", end);
		end = start + c.req.integer("size", 4, 1, 0x7fffffff);
		return true;
	}

	static bool cmdSetWatchpoint(Context& c)
	{
		u32 start, end;
		if (!parseWatchpointRange(c, start, end))
			return false;
		if (end <= start)
			return c.fail("'end' must be greater than 'address'");

		const std::string type = c.req.str("type", "write");
		MemCheckCondition access;
		if (type == "read")
			access = MEMCHECK_READ;
		else if (type == "write")
			access = MEMCHECK_WRITE;
		else if (type == "readwrite")
			access = MEMCHECK_READWRITE;
		else if (type == "onchange")
			access = static_cast<MemCheckCondition>(MEMCHECK_WRITE | MEMCHECK_WRITE_ONCHANGE);
		else
			return c.fail("'type' must be read, write, readwrite or onchange");

		HitOptions options;
		if (!options.parse(c))
			return false;
		const MemCheckResult result = c.req.boolean("enabled", true) ? MEMCHECK_BREAK : MEMCHECK_IGNORE;
		setCallersToLog(c.bpCpu, true, start, options.callersToLog);

		runOnCpuThread([&, cpu = c.bpCpu] {
			CBreakPoints::RemoveMemCheck(cpu, start, end);
			CBreakPoints::AddMemCheck(cpu, start, end, access, result);
			if (options.condition)
				CBreakPoints::ChangeMemCheckAddCond(cpu, start, end, *options.condition);
			if (!options.description.empty())
				CBreakPoints::ChangeMemCheckDescription(cpu, start, end, options.description);
			if (options.maxHits)
				CBreakPoints::ChangeMemCheckMaxHits(cpu, start, end, options.maxHits);
			if (options.log)
				CBreakPoints::ChangeMemCheckInstrumentation(cpu, start, end, true, options.logFormat, !options.stop);
		});
		c.out.field("start", Hex32{start});
		c.out.field("end", Hex32{end});
		return true;
	}

	// By range, or only by start address
	static bool findWatchpoint(Context& c, MemCheck& result)
	{
		u32 start, end;
		if (!parseWatchpointRange(c, start, end))
			return false;
		const bool anyEnd = !c.req.has("end") && !c.req.has("size");
		for (const MemCheck& mc : CBreakPoints::GetMemChecks(c.bpCpu))
		{
			if (mc.start == start && (anyEnd || mc.end == end))
			{
				result = mc;
				return true;
			}
		}
		return c.fail("no watchpoint at that address");
	}

	static bool cmdRemoveWatchpoint(Context& c)
	{
		MemCheck mc;
		if (!findWatchpoint(c, mc))
			return false;
		setCallersToLog(c.bpCpu, true, mc.start, 0);
		runOnCpuThread([&] { CBreakPoints::RemoveMemCheck(mc.cpu, mc.start, mc.end); });
		c.out.field("start", Hex32{mc.start});
		c.out.field("end", Hex32{mc.end});
		return true;
	}

	static bool cmdEnableWatchpoint(Context& c)
	{
		MemCheck mc;
		if (!findWatchpoint(c, mc))
			return false;
		const bool enabled = c.req.boolean("enabled", true);
		runOnCpuThread([&] {
			CBreakPoints::ChangeMemCheck(mc.cpu, mc.start, mc.end, mc.memCond, enabled ? MEMCHECK_BREAK : MEMCHECK_IGNORE);
		});
		c.out.field("start", Hex32{mc.start});
		c.out.field("end", Hex32{mc.end});
		c.out.field("enabled", enabled);
		return true;
	}

	static void writeBreakpoint(JsonWriter& j, const BreakPoint& bp)
	{
		j.beginObject();
		j.field("cpu", cpuName(bp.cpu));
		j.field("address", Hex32{bp.addr});
		j.field("enabled", bp.enabled);
		if (bp.temporary)
			j.field("temporary", true);
		writeCommonFields(j, bp);
		writeFunction(j, "function", debugInterface(bp.cpu == BREAKPOINT_IOP), bp.addr, true);
		j.endObject();
	}

	static void writeWatchpoint(JsonWriter& j, const MemCheck& mc)
	{
		j.beginObject();
		j.field("cpu", cpuName(mc.cpu));
		j.field("start", Hex32{mc.start});
		j.field("end", Hex32{mc.end});
		j.field("type", (mc.memCond & MEMCHECK_WRITE_ONCHANGE) ? "onchange" :
			(mc.memCond & MEMCHECK_READWRITE) == MEMCHECK_READWRITE ? "readwrite" :
			(mc.memCond & MEMCHECK_READ) ? "read" : "write");
		j.field("enabled", mc.result != MEMCHECK_IGNORE);
		writeCommonFields(j, mc);
		if (mc.lastSize != 0)
		{
			j.field("last_pc", Hex32{mc.lastPC});
			j.field("last_access", Hex32{mc.lastAddr});
		}
		j.endObject();
	}

	// Of both CPUs, unless the request has a "cpu"
	static bool cmdListBreakpoints(Context& c)
	{
		const auto forEachCpu = [&c](const auto& fn) {
			for (const BreakPointCpu cpu : DEBUG_CPUS)
				if (!c.req.has("cpu") || cpu == c.bpCpu)
					fn(cpu);
		};
		c.out.beginArray("breakpoints");
		forEachCpu([&c](BreakPointCpu cpu) {
			for (const BreakPoint& bp : CBreakPoints::GetBreakpoints(cpu, c.req.boolean("include_temporary")))
				writeBreakpoint(c.out, bp);
		});
		c.out.endArray();
		c.out.beginArray("watchpoints");
		forEachCpu([&c](BreakPointCpu cpu) {
			for (const MemCheck& mc : CBreakPoints::GetMemChecks(cpu))
				writeWatchpoint(c.out, mc);
		});
		c.out.endArray();
		return true;
	}

	static bool cmdClearBreakpoints(Context& c)
	{
		{
			std::lock_guard lock(s_logMutex);
			s_callersToLog.clear();
		}
		runOnCpuThread([] {
			CBreakPoints::ClearAllBreakPoints();
			CBreakPoints::ClearAllMemChecks();
		});
		return true;
	}

	static constexpr Command s_commands[] = {
		{"set_breakpoint", cmdSetBreakpoint, Needs::VM, true},
		{"remove_breakpoint", cmdRemoveBreakpoint, Needs::VM, true},
		{"enable_breakpoint", cmdEnableBreakpoint, Needs::VM, true},
		{"set_watchpoint", cmdSetWatchpoint, Needs::VM, true},
		{"remove_watchpoint", cmdRemoveWatchpoint, Needs::VM, true},
		{"enable_watchpoint", cmdEnableWatchpoint, Needs::VM, true},
		{"list_breakpoints", cmdListBreakpoints, Needs::Nothing},
		{"clear_breakpoints", cmdClearBreakpoints, Needs::Nothing, true},
		{"get_log", cmdGetLog, Needs::Nothing},
	};
	constinit const std::span<const Command> breakpointCommands = s_commands;
} // namespace DebugServer
