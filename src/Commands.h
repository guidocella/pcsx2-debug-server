// SPDX-FileCopyrightText: 2026 PS2Recomp Debug Bridge
// SPDX-License-Identifier: GPL-3.0+
//
// What the files with the commands share. Handlers read the request's parameters from a Context and write the fields of
// the reply to it.
//
// Reads go straight to the DebugInterface, like in the Qt debugger. Anything that changes the emulator's state
// (breakpoints, registers, memory, pausing, save states) runs on the CPU thread, since breakpoint changes reset the
// recompilers and the VM may only change state there.

#pragma once

#include "DebugTools/Breakpoints.h"
#include "DebugTools/DebugInterface.h"
#include "DebugTools/MipsStackWalk.h"

#include "rapidjson/document.h"
#include "rapidjson/stringbuffer.h"
#include "rapidjson/writer.h"

#include <algorithm>
#include <cmath>
#include <concepts>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace DebugServer
{
	// ------------------------------------------------------------ JSON

	struct Hex32 // written as "0x0012ab34"
	{
		u32 value;
	};

	class JsonWriter
	{
	public:
		void value(std::string_view v) { m_writer.String(v.data(), static_cast<rapidjson::SizeType>(v.size())); }
		void value(const char* v) { value(std::string_view(v)); }
		void value(bool v) { m_writer.Bool(v); }
		void value(std::nullptr_t) { m_writer.Null(); }
		void value(Hex32 v);
		void value(const u128& v); // 32 hex digits
		template <std::integral T>
		void value(T v)
		{
			if constexpr (std::is_signed_v<T>)
				m_writer.Int64(v);
			else
				m_writer.Uint64(v);
		}
		template <std::floating_point T>
		void value(T v)
		{
			if (std::isfinite(v))
				m_writer.Double(v);
			else
				m_writer.Null();
		}

		template <typename T>
		void field(const char* key, const T& v)
		{
			m_writer.Key(key);
			value(v);
		}
		void field(const char* key, const rapidjson::Value& v)
		{
			m_writer.Key(key);
			v.Accept(m_writer);
		}

		// With a key inside objects, without inside arrays.
		void beginObject(const char* key = nullptr) { begin(key); m_writer.StartObject(); }
		void endObject() { m_writer.EndObject(); }
		void beginArray(const char* key = nullptr) { begin(key); m_writer.StartArray(); }
		void endArray() { m_writer.EndArray(); }

		std::string_view result() const { return {m_buffer.GetString(), m_buffer.GetSize()}; }

	private:
		void begin(const char* key)
		{
			if (key)
				m_writer.Key(key);
		}

		rapidjson::StringBuffer m_buffer;
		rapidjson::Writer<rapidjson::StringBuffer> m_writer{m_buffer};
	};

	class Request
	{
	public:
		bool parse(std::string_view line, std::string& error);

		const rapidjson::Value* find(const char* key) const; // nullptr if missing or null
		bool has(const char* key) const { return find(key) != nullptr; }

		std::string str(const char* key, const char* def = "") const;
		bool boolean(const char* key, bool def = false) const;
		s64 integer(const char* key, s64 def = 0) const; // a number, or a string in C's syntax
		int integer(const char* key, int def, int min, int max) const
		{
			return static_cast<int>(std::clamp<s64>(integer(key, static_cast<s64>(def)), min, max));
		}

	private:
		rapidjson::Document m_json;
	};

	// ------------------------------------------------------------ Commands

	struct Context
	{
		const Request& req;
		DebugInterface* cpu;
		BreakPointCpu bpCpu; // the same CPU, for CBreakPoints
		JsonWriter& out;
		std::string& error;

		bool fail(std::string msg)
		{
			error = std::move(msg);
			return false;
		}

		// An address parameter: a number, or an expression of PCSX2's debugger ("1000e0" is hex, "a0+10", "main").
		bool address(const char* key, u32& result, std::optional<u32> def = std::nullopt);
	};

	enum class Needs
	{
		Nothing,
		VM, // a game or the BIOS booted
		Pause, // and paused
	};

	struct Command
	{
		const char* name;
		bool (*handler)(Context&); // returns false after setting the error (see Context::fail)
		Needs needs = Needs::VM;
		bool exclusive = false; // one at a time, among those of all clients
	};

	extern const std::span<const Command> breakpointCommands;
	extern const std::span<const Command> executionCommands;
	extern const std::span<const Command> machineCommands;
	extern const std::span<const Command> memoryCommands;

	// ------------------------------------------------------------ Helpers

	void runOnCpuThread(std::function<void()> fn); // and waits for it

	DebugInterface* debugInterface(bool iop);
	inline const char* cpuName(BreakPointCpu cpu) { return cpu == BREAKPOINT_IOP ? "iop" : "ee"; }

	bool isHex(std::string_view s);
	std::string removeWhitespace(std::string s);

	// Writes the name of the function that starts at or, with containing, contains the address as `key`, if there is one,
	// and the address' offset in it as function_offset if asked to.
	void writeFunction(JsonWriter& j, const char* key, DebugInterface* cpu, u32 address, bool containing, bool offset = false);
	void writeLocation(JsonWriter& j, DebugInterface* cpu, u32 pc); // pc, function and disasm

	// ------------------------------------------------------------ ExecutionCommands.cpp

	std::vector<MipsStackWalk::StackFrame> currentStack(DebugInterface* cpu); // of the running thread
	void cleanUpAfterStop(); // on the CPU thread
	void advanceFrames(Context& c, u32 frames); // from a pause; writes timed_out and stop
} // namespace DebugServer
