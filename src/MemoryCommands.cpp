// SPDX-FileCopyrightText: 2026 PS2Recomp Debug Bridge
// SPDX-License-Identifier: GPL-3.0+
//
// Registers, memory, assembly, expressions and symbols.

#include "Commands.h"

#include "Config.h"
#include "DebugTools/Debug.h"
#include "DebugTools/MipsAssembler.h"
#include "DebugTools/SymbolImporter.h"
#include "GS.h"
#include "Memory.h"

#include "common/StringUtil.h"

#include <cstdio>
#include <cstdlib>

namespace DebugServer
{
	static constexpr int MAX_READ = 1024 * 1024;
	static constexpr u32 MAX_SEARCH = 64 * 1024 * 1024;

	static std::string toHex(std::span<const u8> bytes)
	{
		static constexpr char digits[] = "0123456789abcdef";
		std::string hex;
		hex.reserve(bytes.size() * 2);
		for (const u8 b : bytes)
		{
			hex += digits[b >> 4];
			hex += digits[b & 15];
		}
		return hex;
	}

	// ------------------------------------------------------------ Registers

	// By index or name; -1 if the request has none.
	static bool parseCategory(Context& c, int& category)
	{
		category = -1;
		const rapidjson::Value* v = c.req.find("category");
		if (!v)
			return true;
		const int count = c.cpu->getRegisterCategoryCount();
		if (v->IsNumber())
		{
			category = static_cast<int>(c.req.integer("category"));
			return (category >= 0 && category < count) || c.fail("register category out of range");
		}
		const std::string name = c.req.str("category");
		for (int i = 0; i < count; i++)
		{
			if (StringUtil::compareNoCase(c.cpu->getRegisterCategoryName(i), name))
				category = i;
		}
		return category >= 0 || c.fail("unknown register category '" + name + "'");
	}

	static bool cmdReadRegisters(Context& c)
	{
		int category;
		if (!parseCategory(c, category))
			return false;
		const int first = category >= 0 ? category : 0;
		const int last = category >= 0 ? category + 1 : c.cpu->getRegisterCategoryCount();

		c.out.field("pc", Hex32{c.cpu->getPC()});
		c.out.field("hi", c.cpu->getHI());
		c.out.field("lo", c.cpu->getLO());
		c.out.beginArray("categories");
		for (int i = first; i < last; i++)
		{
			c.out.beginObject();
			c.out.field("name", c.cpu->getRegisterCategoryName(i));
			c.out.field("index", i);
			c.out.field("bits", c.cpu->getRegisterSize(i));
			c.out.beginArray("registers");
			for (int r = 0; r < c.cpu->getRegisterCount(i); r++)
			{
				c.out.beginObject();
				c.out.field("name", c.cpu->getRegisterName(i, r));
				c.out.field("value", c.cpu->getRegister(i, r));
				c.out.field("display", c.cpu->getRegisterString(i, r));
				c.out.endObject();
			}
			c.out.endArray();
			c.out.endObject();
		}
		c.out.endArray();
		return true;
	}

	static bool parseU128(std::string s, u128& out)
	{
		if (s.starts_with("0x") || s.starts_with("0X"))
			s.erase(0, 2);
		if (s.empty() || s.size() > 32 || !isHex(s))
			return false;
		s.insert(0, 32 - s.size(), '0');
		for (int i = 0; i < 4; i++)
			out._u32[i] = static_cast<u32>(std::strtoul(s.substr(24 - i * 8, 8).c_str(), nullptr, 16));
		return true;
	}

	static bool findRegister(Context& c, const std::string& name, int& category, int& index)
	{
		for (category = 0; category < c.cpu->getRegisterCategoryCount(); category++)
		{
			for (index = 0; index < c.cpu->getRegisterCount(category); index++)
			{
				if (StringUtil::compareNoCase(c.cpu->getRegisterName(category, index), name))
					return true;
			}
		}
		return c.fail("unknown register '" + name + "'");
	}

	static bool cmdWriteRegister(Context& c)
	{
		int category, index;
		if (const std::string name = c.req.str("name"); !name.empty())
		{
			if (!findRegister(c, name, category, index))
				return false;
		}
		else
		{
			if (!parseCategory(c, category))
				return false;
			category = std::max(category, 0);
			index = static_cast<int>(c.req.integer("index", -1));
			if (index < 0 || index >= c.cpu->getRegisterCount(category))
				return c.fail("register index out of range (or pass 'name')");
		}

		u128 value = {};
		const rapidjson::Value* v = c.req.find("value");
		if (!v)
			return c.fail("missing parameter 'value'");
		if (v->IsNumber())
		{
			// Only the low half
			value = c.cpu->getRegister(category, index);
			value._u64[0] = static_cast<u64>(c.req.integer("value"));
		}
		else if (!parseU128(c.req.str("value"), value))
		{
			return c.fail("'value' must be a hex string of up to 128 bits");
		}

		runOnCpuThread([&] { c.cpu->setRegister(category, index, value); });
		c.out.field("register", c.cpu->getRegisterName(category, index));
		c.out.field("value", c.cpu->getRegister(category, index));
		return true;
	}

	static bool cmdSetPc(Context& c)
	{
		u32 pc;
		if (!c.address("value", pc))
			return false;
		runOnCpuThread([&] { c.cpu->setPc(pc); });
		c.out.field("pc", Hex32{c.cpu->getPC()});
		return true;
	}

	// ------------------------------------------------------------ Memory

	// EE hardware registers (0x10000000-0x1000ffff: timers, IPU, GIF, VIF, DMA, INTC) and the GS' privileged registers
	// (0x12000000-0x12001fff) are read from PCSX2's copies, without the side effects of a CPU read (FIFOs). The
	// DebugInterface gives nothing there.
	static u8 readByte(Context& c, u32 address, bool& valid)
	{
		if (c.bpCpu == BREAKPOINT_EE)
		{
			const u32 p = address & 0x1fffffff;
			if (p >= 0x10000000 && p < 0x10010000)
				return psHu8(p);
			if (p >= 0x12000000 && p < 0x12002000)
				return *PS2GS_BASE(p);
		}
		return c.cpu->Read8(address, &valid);
	}

	static bool cmdReadMemory(Context& c)
	{
		u32 address;
		if (!c.address("address", address))
			return false;
		std::vector<u8> bytes(c.req.integer("length", 256, 0, MAX_READ));
		int invalid = 0;
		for (size_t i = 0; i < bytes.size(); i++)
		{
			bool valid = true;
			bytes[i] = readByte(c, address + static_cast<u32>(i), valid);
			invalid += !valid;
		}
		c.out.field("address", Hex32{address});
		c.out.field("length", bytes.size());
		c.out.field("invalid_bytes", invalid);
		c.out.field("hex", toHex(bytes));
		return true;
	}

	static bool cmdWriteMemory(Context& c)
	{
		u32 address;
		if (!c.address("address", address))
			return false;
		const std::string hex = removeWhitespace(c.req.str("data"));
		if (hex.size() % 2 != 0 || !isHex(hex))
			return c.fail("'data' must be an even-length hex string");
		const std::vector<u8> bytes = *StringUtil::DecodeHex(hex);

		size_t written = 0;
		runOnCpuThread([&] {
			for (size_t i = 0; i < bytes.size(); i++)
				written += c.cpu->Write8(address + static_cast<u32>(i), bytes[i]);
		});
		if (written != bytes.size())
			return c.fail("only " + std::to_string(written) + " of " + std::to_string(bytes.size()) + " bytes were writable");
		c.out.field("address", Hex32{address});
		c.out.field("written", written);
		return true;
	}

	// As hex, since game strings are often Shift-JIS rather than ASCII
	static bool cmdReadString(Context& c)
	{
		u32 address;
		if (!c.address("address", address))
			return false;
		const size_t maxLength = c.req.integer("max_length", 256, 1, 65536);

		std::vector<u8> bytes;
		bool terminated = false;
		while (bytes.size() < maxLength)
		{
			bool valid = true;
			const u8 b = c.cpu->Read8(address + static_cast<u32>(bytes.size()), &valid);
			terminated = valid && b == 0;
			if (!valid || terminated)
				break;
			bytes.push_back(b);
		}
		c.out.field("address", Hex32{address});
		c.out.field("length", bytes.size());
		c.out.field("terminated", terminated);
		c.out.field("hex", toHex(bytes));
		return true;
	}

	static bool cmdFindMemory(Context& c)
	{
		static constexpr s16 WILDCARD = -1, INVALID = -2;

		u32 start, end;
		if (!c.address("start", start, 0x00100000u) || !c.address("end", end, 0x02000000u))
			return false;
		if (end <= start)
			return c.fail("'end' must be greater than 'start'");
		const u32 size = end - start;
		if (size > MAX_SEARCH)
			return c.fail("search range is limited to 64MB");
		const size_t maxResults = c.req.integer("max_results", 50, 1, 10000);
		const u32 align = c.req.integer("align", 1, 1, 16);

		const std::string pattern = removeWhitespace(c.req.str("pattern"));
		if (pattern.empty() || pattern.size() % 2 != 0)
			return c.fail("'pattern' must be pairs of hex digits or ??");
		std::vector<s16> needle;
		for (size_t i = 0; i < pattern.size(); i += 2)
		{
			const std::string byte = pattern.substr(i, 2);
			if (byte != "??" && !isHex(byte))
				return c.fail("invalid pattern byte '" + byte + "'");
			needle.push_back(byte == "??" ? WILDCARD : static_cast<s16>(std::strtoul(byte.c_str(), nullptr, 16)));
		}

		std::vector<s16> memory(size);
		for (u32 i = 0; i < size; i++)
		{
			bool valid = true;
			const u8 b = c.cpu->Read8(start + i, &valid);
			memory[i] = valid ? b : INVALID;
		}

		size_t found = 0;
		bool truncated = false;
		c.out.beginArray("matches");
		for (u32 i = 0; i + needle.size() <= size && !truncated; i += align)
		{
			const bool match = std::equal(needle.begin(), needle.end(), memory.begin() + i,
				[](s16 wanted, s16 byte) { return byte != INVALID && (wanted == WILDCARD || wanted == byte); });
			if (!match)
				continue;
			truncated = found++ == maxResults;
			if (!truncated)
				c.out.value(Hex32{start + i});
		}
		c.out.endArray();
		c.out.field("truncated", truncated);
		return true;
	}

	// ------------------------------------------------------------ Assembly

	static bool cmdDisassemble(Context& c)
	{
		const u32 pc = c.cpu->getPC();
		u32 address;
		if (!c.address("address", address, pc))
			return false;
		const int before = c.req.integer("before", 0, 0, 500);
		const int count = c.req.integer("count", 20, 1, 1000) + before;
		const bool simplify = c.req.boolean("simplify", true);

		address = (address & ~3u) - before * 4;
		c.out.beginArray("instructions");
		for (int i = 0; i < count && c.cpu->isValidAddress(address); i++, address += 4)
		{
			c.out.beginObject();
			c.out.field("address", Hex32{address});
			c.out.field("opcode", Hex32{c.cpu->Read32(address)});
			c.out.field("disasm", c.cpu->disasm(address, simplify));
			writeFunction(c.out, "label", c.cpu, address, false);
			if (address == pc)
				c.out.field("is_pc", true);
			if (CBreakPoints::IsAddressBreakPoint(c.bpCpu, address))
				c.out.field("breakpoint", true);
			c.out.endObject();
		}
		c.out.endArray();
		return true;
	}

	struct SourceInstruction
	{
		std::string text;
		std::string source; // the line it's from
	};

	// PCSX2's assembler has no "li reg, imm", so expand it into addiu, ori or lui+ori. imm is an expression like the
	// assembler's immediates, so bare numbers are hex. Other lines are left as they are.
	static bool expandLine(DebugInterface* cpu, const std::string& line, std::vector<SourceInstruction>& out, std::string& error)
	{
		const size_t space = line.find_first_of(" \t");
		if (space == std::string::npos || !StringUtil::compareNoCase(line.substr(0, space), "li"))
		{
			out.push_back({line, line});
			return true;
		}
		const std::string operands = line.substr(space + 1);
		const size_t comma = operands.find(',');
		if (comma == std::string::npos)
		{
			error = "expected 'li reg, imm'";
			return false;
		}
		const std::string reg = removeWhitespace(operands.substr(0, comma));
		const std::string imm(StringUtil::StripWhitespace(std::string_view(operands).substr(comma + 1)));
		u64 value;
		if (imm.empty() || !cpu->evaluateExpression(imm.c_str(), value, error))
		{
			if (error.empty())
				error = "invalid immediate '" + imm + "'";
			return false;
		}
		if (value > 0xffffffffull && static_cast<s64>(value) < INT32_MIN)
		{
			error = "'" + imm + "' does not fit in 32 bits";
			return false;
		}

		const auto add = [&](const char* format, auto... args) {
			char buf[64];
			std::snprintf(buf, sizeof(buf), format, reg.c_str(), args...);
			out.push_back({buf, line});
		};
		const u32 v = static_cast<u32>(value);
		const s32 s = static_cast<s32>(value);
		if (s >= -0x8000 && s < 0x8000)
		{
			add("addiu %s,zero,%s0x%x", s < 0 ? "-" : "", s < 0 ? -s : s);
		}
		else if (v <= 0xffff)
		{
			add("ori %s,zero,0x%x", v);
		}
		else
		{
			add("lui %s,0x%x", v >> 16);
			if (v & 0xffff)
				add("ori %s,%s,0x%x", reg.c_str(), v & 0xffff);
		}
		return true;
	}

	// Assembles instructions separated by newlines or ";" with PCSX2's assembler. Immediates are expressions like
	// elsewhere, so "j 1cd108" jumps to 0x1cd108.
	static bool cmdAssemble(Context& c)
	{
		u32 address;
		if (!c.address("address", address))
			return false;
		const bool write = c.req.boolean("write");

		std::string code = c.req.str("code");
		std::ranges::replace(code, ';', '\n');
		std::vector<SourceInstruction> instructions;
		int number = 0;
		for (std::string_view view : StringUtil::SplitString(code, '\n'))
		{
			view = StringUtil::StripWhitespace(view.substr(0, view.find("//")));
			if (view.empty())
				continue;
			const std::string line(view);
			std::string error;
			number++;
			if (!expandLine(c.cpu, line, instructions, error))
				return c.fail("cannot assemble line " + std::to_string(number) + " ('" + line + "'): " + error);
		}
		if (instructions.empty())
			return c.fail("'code' has no instructions");

		std::vector<u32> words;
		for (const auto& [text, source] : instructions)
		{
			u32 word;
			std::string error;
			if (!MipsAssembleOpcode(text.c_str(), c.cpu, address + static_cast<u32>(words.size() * 4), word, error))
				return c.fail("cannot assemble '" + source + "'" + (text != source ? " ('" + text + "')" : "") + ": " + error);
			words.push_back(word);
		}

		if (write)
		{
			bool ok = true;
			runOnCpuThread([&] {
				for (size_t i = 0; i < words.size(); i++)
					ok &= c.cpu->Write32(address + static_cast<u32>(i * 4), words[i]);
			});
			if (!ok)
				return c.fail("the address range is not writable");
		}

		c.out.beginArray("instructions");
		for (size_t i = 0; i < words.size(); i++, address += 4)
		{
			c.out.beginObject();
			c.out.field("address", Hex32{address});
			c.out.field("opcode", Hex32{words[i]});
			c.out.field("source", instructions[i].source);
			// To check it, e.g. jump targets
			if (c.bpCpu == BREAKPOINT_EE)
			{
				std::string disasm;
				R5900::disR5900Fasm(disasm, words[i], address, false);
				c.out.field("disasm", disasm);
			}
			c.out.endObject();
		}
		c.out.endArray();
		c.out.field("written", write);
		return true;
	}

	static bool cmdEvaluate(Context& c)
	{
		u64 result = 0;
		std::string error;
		if (!c.cpu->evaluateExpression(c.req.str("expression").c_str(), result, error))
			return c.fail(error.empty() ? "invalid expression" : error);
		char hex[24];
		std::snprintf(hex, sizeof(hex), "0x%llx", static_cast<unsigned long long>(result));
		c.out.field("value", result);
		c.out.field("hex", hex);
		c.out.field("signed", static_cast<s32>(result));
		return true;
	}

	// ------------------------------------------------------------ Symbols

	static const char* symbolKindName(ccc::SymbolDescriptor d)
	{
		switch (d)
		{
			case ccc::DATA_TYPE: return "data_type";
			case ccc::FUNCTION: return "function";
			case ccc::GLOBAL_VARIABLE: return "global_variable";
			case ccc::LABEL: return "label";
			case ccc::LOCAL_VARIABLE: return "local_variable";
			case ccc::MODULE: return "module";
			case ccc::PARAMETER_VARIABLE: return "parameter_variable";
			case ccc::SECTION: return "section";
			case ccc::SOURCE_FILE: return "source_file";
			case ccc::SYMBOL_SOURCE: return "symbol_source";
		}
		return "unknown";
	}

	// Runs PCSX2's symbol import and function scan again for the current ELF, in the background, with the options in
	// Settings > Debug > Analysis.
	static bool cmdAnalyze(Context& c)
	{
		runOnCpuThread([] { R5900SymbolImporter.LoadAndAnalyseElf(EmuConfig.DebuggerAnalysis); });
		return true;
	}

	static bool cmdLookupSymbol(Context& c)
	{
		const SymbolGuardian& symbols = c.cpu->GetSymbolGuardian();
		SymbolInfo symbol;
		if (c.req.has("name"))
		{
			symbol = symbols.SymbolWithName(c.req.str("name"));
		}
		else
		{
			u32 address;
			if (!c.address("address", address))
				return false;
			symbol = symbols.SymbolOverlappingAddress(address);
			if (symbol.address.valid())
				c.out.field("offset", address - symbol.address.value);
		}
		if (!symbol.address.valid() && symbol.name.empty())
			return c.fail("no matching symbol");
		c.out.field("name", symbol.name);
		if (symbol.address.valid())
			c.out.field("address", Hex32{symbol.address.value});
		c.out.field("size", symbol.size);
		if (symbol.descriptor)
			c.out.field("kind", symbolKindName(*symbol.descriptor));
		return true;
	}

	static bool cmdListFunctions(Context& c)
	{
		u32 start, end;
		if (!c.address("start", start, 0u) || !c.address("end", end, 0xffffffffu))
			return false;
		const std::string filter = StringUtil::toLower(c.req.str("filter"));
		const size_t limit = c.req.integer("limit", 100, 1, 100000);

		struct Function
		{
			std::string name;
			u32 address;
			u32 size;
		};
		std::vector<Function> functions;
		c.cpu->GetSymbolGuardian().Read([&](const ccc::SymbolDatabase& db) {
			for (const ccc::Function& f : db.functions)
			{
				if (f.address().valid() && f.address().value >= start && f.address().value < end &&
					StringUtil::toLower(f.name()).find(filter) != std::string::npos)
					functions.push_back({f.name(), f.address().value, f.size()});
			}
		});
		std::ranges::sort(functions, {}, &Function::address);
		c.out.field("total", functions.size());
		functions.resize(std::min(functions.size(), limit));
		c.out.beginArray("functions");
		for (const Function& f : functions)
		{
			c.out.beginObject();
			c.out.field("name", f.name);
			c.out.field("address", Hex32{f.address});
			c.out.field("size", f.size);
			c.out.endObject();
		}
		c.out.endArray();
		return true;
	}

	static constexpr Command s_commands[] = {
		{"read_registers", cmdReadRegisters},
		{"write_register", cmdWriteRegister, Needs::Pause, true},
		{"set_pc", cmdSetPc, Needs::Pause, true},
		{"read_memory", cmdReadMemory},
		{"write_memory", cmdWriteMemory, Needs::VM, true},
		{"read_string", cmdReadString},
		{"find_memory", cmdFindMemory},
		{"disassemble", cmdDisassemble},
		{"assemble", cmdAssemble, Needs::VM, true},
		{"evaluate", cmdEvaluate},
		{"analyze", cmdAnalyze, Needs::VM, true},
		{"lookup_symbol", cmdLookupSymbol},
		{"list_functions", cmdListFunctions},
	};
	constinit const std::span<const Command> memoryCommands = s_commands;
} // namespace DebugServer
