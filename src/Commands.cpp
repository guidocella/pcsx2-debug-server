// SPDX-FileCopyrightText: 2026 PS2Recomp Debug Bridge
// SPDX-License-Identifier: GPL-3.0+

#include "Commands.h"

#include "Host.h"

#include "common/StringUtil.h"

#include "rapidjson/error/en.h"

#include <cctype>
#include <cstdio>
#include <cstdlib>

namespace DebugServer
{
	void JsonWriter::value(Hex32 v)
	{
		char buf[16];
		std::snprintf(buf, sizeof(buf), "0x%08x", v.value);
		value(buf);
	}

	void JsonWriter::value(const u128& v)
	{
		char buf[40];
		std::snprintf(buf, sizeof(buf), "%08x%08x%08x%08x", v._u32[3], v._u32[2], v._u32[1], v._u32[0]);
		value(buf);
	}

	bool Request::parse(std::string_view line, std::string& error)
	{
		m_json.Parse<rapidjson::kParseIterativeFlag>(line.data(), line.size());
		if (m_json.HasParseError())
		{
			error = "JSON parse error at offset " + std::to_string(m_json.GetErrorOffset()) + ": " +
				rapidjson::GetParseError_En(m_json.GetParseError());
			m_json.SetObject(); // so that the parameters can be read anyway
			return false;
		}
		if (!m_json.IsObject())
		{
			error = "the request must be a JSON object";
			m_json.SetObject();
			return false;
		}
		return true;
	}

	const rapidjson::Value* Request::find(const char* key) const
	{
		const auto it = m_json.FindMember(key);
		return it != m_json.MemberEnd() && !it->value.IsNull() ? &it->value : nullptr;
	}

	std::string Request::str(const char* key, const char* def) const
	{
		const rapidjson::Value* v = find(key);
		if (v && v->IsString())
			return {v->GetString(), v->GetStringLength()};
		if (v && v->IsNumber())
			return std::to_string(integer(key));
		return def;
	}

	bool Request::boolean(const char* key, bool def) const
	{
		const rapidjson::Value* v = find(key);
		return v && v->IsBool() ? v->GetBool() : def;
	}

	s64 Request::integer(const char* key, s64 def) const
	{
		const rapidjson::Value* v = find(key);
		if (!v)
			return def;
		if (v->IsInt64())
			return v->GetInt64();
		if (v->IsUint64())
			return static_cast<s64>(v->GetUint64());
		if (v->IsDouble())
			return static_cast<s64>(v->GetDouble());
		if (v->IsString() && v->GetStringLength() > 0)
			return std::strtoll(v->GetString(), nullptr, 0);
		return def;
	}

	bool Context::address(const char* key, u32& result, std::optional<u32> def)
	{
		const rapidjson::Value* v = req.find(key);
		if (!v)
		{
			if (!def)
				return fail(std::string("missing parameter '") + key + "'");
			result = *def;
			return true;
		}
		if (v->IsNumber())
		{
			result = static_cast<u32>(req.integer(key));
			return true;
		}
		if (!v->IsString())
			return fail(std::string("parameter '") + key + "' must be a number or expression string");

		u64 value = 0;
		std::string why;
		if (!cpu->evaluateExpression(v->GetString(), value, why))
			return fail(std::string("cannot evaluate '") + key + "' (" + v->GetString() + "): " + why);
		result = static_cast<u32>(value);
		return true;
	}

	void runOnCpuThread(std::function<void()> fn)
	{
		Host::RunOnCPUThread(std::move(fn), true);
	}

	DebugInterface* debugInterface(bool iop)
	{
		return iop ? static_cast<DebugInterface*>(&r3000Debug) : &r5900Debug;
	}

	bool isHex(std::string_view s)
	{
		return s.find_first_not_of("0123456789abcdefABCDEF") == std::string_view::npos;
	}

	std::string removeWhitespace(std::string s)
	{
		std::erase_if(s, [](unsigned char ch) { return std::isspace(ch); });
		return s;
	}

	void writeFunction(JsonWriter& j, const char* key, DebugInterface* cpu, u32 address, bool containing, bool offset)
	{
		const SymbolGuardian& symbols = cpu->GetSymbolGuardian();
		const FunctionInfo fn = containing ? symbols.FunctionOverlappingAddress(address) : symbols.FunctionStartingAtAddress(address);
		if (!fn.address.valid() || fn.name.empty())
			return;
		j.field(key, fn.name);
		if (offset)
			j.field("function_offset", address - fn.address.value);
	}

	void writeLocation(JsonWriter& j, DebugInterface* cpu, u32 pc)
	{
		j.field("pc", Hex32{pc});
		writeFunction(j, "function", cpu, pc, true, true);
		j.field("disasm", cpu->isValidAddress(pc) ? cpu->disasm(pc, true) : std::string("<invalid address>"));
	}
} // namespace DebugServer
