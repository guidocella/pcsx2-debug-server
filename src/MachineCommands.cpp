// SPDX-FileCopyrightText: 2026 PS2Recomp Debug Bridge
// SPDX-License-Identifier: GPL-3.0+
//
// The console and the emulator: the game, controllers, screenshots, save states, cheats, settings and performance.

#include "Commands.h"

#include "Counters.h"
#include "GS/GSPerfMon.h"
#include "Host.h"
#include "MTGS.h"
#include "Patch.h"
#include "PerformanceMetrics.h"
#include "R5900.h"
#include "SIO/Pad/Pad.h"
#include "SIO/Pad/PadDualshock2.h"
#include "VMManager.h"

#include "common/Error.h"
#include "common/Image.h"
#include "common/StringUtil.h"

#include <chrono>
#include <cstdio>
#include <iterator>
#include <thread>

namespace DebugServer
{
	static bool cmdPing(Context& c)
	{
		c.out.field("server", "pcsx2-debug-server");
		c.out.field("protocol", 3);
		return true;
	}

	static bool cmdStatus(Context& c)
	{
		const auto crc = [&c](const char* key, u32 value) {
			char buf[16];
			std::snprintf(buf, sizeof(buf), "%08X", value);
			c.out.field(key, buf);
		};
		const bool alive = c.cpu->isAlive();
		c.out.field("alive", alive);
		if (!alive)
			return true;
		c.out.field("paused", c.cpu->isCpuPaused());
		c.out.field("ee_pc", Hex32{r5900Debug.getPC()});
		c.out.field("iop_pc", Hex32{r3000Debug.getPC()});
		c.out.field("ee_cycles", cpuRegs.cycle); // getCycles() truncates to 32 bits, which wrap every ~15 s
		c.out.field("title", VMManager::GetTitle(true));
		c.out.field("serial", VMManager::GetDiscSerial());
		c.out.field("disc_version", VMManager::GetDiscVersion());
		crc("disc_crc", VMManager::GetDiscCRC());
		crc("elf_crc", VMManager::GetCurrentCRC());
		c.out.field("breakpoints", CBreakPoints::GetNumBreakpoints());
		c.out.field("watchpoints", CBreakPoints::GetNumMemchecks());
		return true;
	}

	// ------------------------------------------------------------ Controllers
	//
	// Inputs are set like bound host buttons are, so they last until changed, by us or by an event of the real controller
	// for the same input.

	static constexpr const char* s_inputNames[] = {
		"up", "right", "down", "left", "triangle", "circle", "cross", "square",
		"select", "start", "l1", "l2", "r1", "r2", "l3", "r3", "analog", "pressure",
		"l_up", "l_right", "l_down", "l_left", "r_up", "r_right", "r_down", "r_left",
	};
	static_assert(std::size(s_inputNames) == PadDualshock2::Inputs::LENGTH);

	struct Input
	{
		u32 index;
		float value;
	};

	static bool parsePort(Context& c, u32& port)
	{
		const s64 number = c.req.integer("port", 1);
		if (number < 1 || number > static_cast<s64>(Pad::NUM_CONTROLLER_PORTS))
			return c.fail("'port' must be between 1 and " + std::to_string(Pad::NUM_CONTROLLER_PORTS));
		port = static_cast<u32>(number - 1);
		const PadBase* pad = Pad::GetPad(static_cast<u8>(port));
		if (!pad || pad->GetType() != Pad::ControllerType::DualShock2)
			return c.fail("port " + std::to_string(number) + " has no DualShock 2 controller configured");
		return true;
	}

	// "cross,start,l_left=0.5": values go from 0 to 1, the default.
	static bool parseInputs(Context& c, std::vector<Input>& inputs)
	{
		const std::string list = removeWhitespace(c.req.str("inputs"));
		for (const std::string_view item : StringUtil::SplitString(list, ','))
		{
			const size_t equals = item.find('=');
			const std::string_view name = item.substr(0, equals);
			float value = 1.0f;
			if (equals != std::string_view::npos)
			{
				std::string_view rest;
				const std::optional<float> parsed = StringUtil::FromChars<float>(item.substr(equals + 1), &rest);
				if (!parsed || !rest.empty() || !(*parsed >= 0.0f && *parsed <= 1.0f))
					return c.fail("input value in '" + std::string(item) + "' must be between 0 and 1");
				value = *parsed;
			}
			const auto it = std::ranges::find_if(s_inputNames, [name](const char* n) { return StringUtil::compareNoCase(n, name); });
			if (it == std::end(s_inputNames))
				return c.fail("unknown input '" + std::string(name) + "'");
			inputs.push_back({static_cast<u32>(it - std::begin(s_inputNames)), value});
		}
		return true;
	}

	static bool parsePad(Context& c, u32& port, std::vector<Input>& inputs)
	{
		if (!parsePort(c, port) || !parseInputs(c, inputs))
			return false;
		return !inputs.empty() || c.fail("'inputs' is empty");
	}

	static void setInputs(u32 port, const std::vector<Input>& inputs)
	{
		runOnCpuThread([&] {
			for (const Input& input : inputs)
				Pad::SetControllerState(port, input.index, input.value);
		});
	}

	static void releaseInputs(u32 port, std::vector<Input> inputs)
	{
		for (Input& input : inputs)
			input.value = 0.0f;
		setInputs(port, inputs);
	}

	static bool cmdPadSet(Context& c)
	{
		u32 port;
		std::vector<Input> inputs;
		if (!parsePad(c, port, inputs))
			return false;
		setInputs(port, inputs);
		return true;
	}

	static bool cmdPadRelease(Context& c)
	{
		u32 port;
		std::vector<Input> inputs;
		if (!parsePort(c, port) || !parseInputs(c, inputs))
			return false;
		if (inputs.empty())
		{
			for (u32 i = 0; i < std::size(s_inputNames); i++)
				inputs.push_back({i});
		}
		releaseInputs(port, std::move(inputs));
		return true;
	}

	// Holds the inputs for some frames. From a pause this advances exactly those frames and stays paused, so the result is
	// deterministic; otherwise it waits for that many vsyncs.
	static bool cmdPadPress(Context& c)
	{
		u32 port;
		std::vector<Input> inputs;
		if (!parsePad(c, port, inputs))
			return false;
		const u32 frames = c.req.integer("frames", 4, 1, 3600);

		setInputs(port, inputs);
		if (c.cpu->isCpuPaused())
		{
			advanceFrames(c, frames);
		}
		else
		{
			const uint start = g_FrameCount;
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10) + std::chrono::milliseconds(frames * 50);
			while (g_FrameCount - start < frames && VMManager::HasValidVM() && !c.cpu->isCpuPaused() &&
				   std::chrono::steady_clock::now() < deadline)
				std::this_thread::sleep_for(std::chrono::milliseconds(2));
			c.out.field("frames_elapsed", g_FrameCount - start);
		}
		releaseInputs(port, std::move(inputs));
		return true;
	}

	// ------------------------------------------------------------ Screenshots

	static std::string base64(std::span<const u8> data)
	{
		static constexpr char digits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
		std::string out;
		out.reserve((data.size() + 2) / 3 * 4);
		for (size_t i = 0; i < data.size(); i += 3)
		{
			const size_t n = std::min<size_t>(data.size() - i, 3);
			const u32 v = (data[i] << 16) | (n > 1 ? data[i + 1] << 8 : 0) | (n > 2 ? data[i + 2] : 0);
			out += digits[v >> 18];
			out += digits[(v >> 12) & 63];
			out += n > 1 ? digits[(v >> 6) & 63] : '=';
			out += n > 2 ? digits[v & 63] : '=';
		}
		return out;
	}

	static bool cmdScreenshot(Context& c)
	{
		const u32 width = c.req.integer("width", 0, 0, 4096);
		const u32 height = c.req.integer("height", 0, 0, 4096);
		const u8 quality = static_cast<u8>(c.req.integer("quality", 20, 1, 100));

		u32 w = 0, h = 0;
		std::vector<u32> pixels;
		bool ok = false;
		runOnCpuThread([&] { ok = MTGS::SaveMemorySnapshot(width, height, true, true, &w, &h, &pixels); });
		if (!ok || pixels.empty())
			return c.fail("the GS has no frame to capture");
		for (u32& p : pixels)
			p |= 0xff000000; // the alpha of the display output is meaningless
		const auto png = RGBA8Image(w, h, std::move(pixels)).SaveToBuffer("screenshot.png", quality);
		if (!png)
			return c.fail("PNG encoding failed");
		c.out.field("width", w);
		c.out.field("height", h);
		c.out.field("png_base64", base64(*png));
		return true;
	}

	// ------------------------------------------------------------ Save states

	struct State
	{
		std::string path;
		s32 slot; // if there is no path

		bool parse(Context& c)
		{
			path = c.req.str("path");
			slot = static_cast<s32>(c.req.integer("slot", -1));
			return !path.empty() || (slot >= 1 && slot <= 10) || c.fail("pass 'path' or a 'slot' between 1 and 10");
		}
	};

	static bool cmdSaveState(Context& c)
	{
		State state;
		if (!state.parse(c))
			return false;
		std::string error;
		runOnCpuThread([&] {
			const auto onError = [&error](const std::string& msg) { error = msg; };
			if (!state.path.empty())
				VMManager::SaveState(state.path.c_str(), false, false, onError);
			else
				VMManager::SaveStateToSlot(state.slot, false, onError);
		});
		if (!error.empty())
			return c.fail(error);
		if (!state.path.empty())
			c.out.field("path", state.path);
		else
			c.out.field("slot", state.slot);
		return true;
	}

	static bool cmdLoadState(Context& c)
	{
		State state;
		if (!state.parse(c))
			return false;
		bool ok = false;
		Error error;
		runOnCpuThread([&] {
			ok = !state.path.empty() ? VMManager::LoadState(state.path.c_str(), &error) :
									   VMManager::LoadStateFromSlot(state.slot, false, &error);
			if (ok)
				cleanUpAfterStop();
		});
		if (!ok)
			return c.fail(error.GetDescription().empty() ? "failed to load state" : error.GetDescription());
		c.out.field("paused", c.cpu->isCpuPaused());
		c.out.field("pc", Hex32{r5900Debug.getPC()});
		return true;
	}

	// ------------------------------------------------------------ Cheats, settings and performance

	static bool cmdReloadCheats(Context& c)
	{
		runOnCpuThread([] {
			VMManager::ReloadGameSettings(); // has the list of enabled cheats
			VMManager::ReloadPatches(true, true, true, true);
		});
		c.out.field("cheats_enabled", static_cast<bool>(EmuConfig.EnableCheats));
		c.out.field("cheats", Patch::GetActiveCheatsCount());
		c.out.field("patches", Patch::GetActivePatchesCount());
		c.out.field("gamedb_patches", Patch::GetActiveGameDBPatchesCount());
		return true;
	}

	// Changes a setting of PCSX2.ini in memory and applies it. It is only written to disk with "commit", or when the UI
	// saves the settings later. The game's own settings still override it.
	static bool cmdSetSetting(Context& c)
	{
		const std::string section = c.req.str("section");
		const std::string key = c.req.str("key");
		if (section.empty() || key.empty())
			return c.fail("section and key are required");
		const std::string value = c.req.str("value");

		const bool exists = Host::ContainsBaseSettingValue(section.c_str(), key.c_str());
		const std::string old = Host::GetBaseStringSettingValue(section.c_str(), key.c_str());
		if (c.req.has("value"))
		{
			runOnCpuThread([&] {
				Host::SetBaseStringSettingValue(section.c_str(), key.c_str(), value.c_str());
				if (c.req.boolean("commit"))
					Host::CommitBaseSettingChanges();
				VMManager::ApplySettings();
			});
		}
		if (exists)
			c.out.field("old", old);
		else
			c.out.field("old", nullptr);
		c.out.field("value", c.req.has("value") ? value : old);
		return true;
	}

	static bool cmdPerf(Context& c)
	{
		c.out.field("speed", PerformanceMetrics::GetSpeed());
		c.out.field("fps", PerformanceMetrics::GetFPS());
		c.out.field("internal_fps", PerformanceMetrics::GetInternalFPS());
		c.out.field("vps", PerformanceMetrics::GetAvgVPS());
		c.out.field("frame_time_ms", PerformanceMetrics::GetAverageFrameTime());
		c.out.field("frame_time_max_ms", PerformanceMetrics::GetMaximumFrameTime());
		c.out.field("ee_thread_usage", PerformanceMetrics::GetCPUThreadUsage());
		c.out.field("gs_thread_usage", PerformanceMetrics::GetGSThreadUsage());
		c.out.field("vu_thread_usage", PerformanceMetrics::GetVUThreadUsage());
		c.out.field("gpu_usage", PerformanceMetrics::GetGPUUsage());

		static constexpr std::pair<const char*, GSPerfMon::counter_t> counters[] = {
			{"prims", GSPerfMon::Prim},
			{"draws", GSPerfMon::Draw},
			{"draw_calls", GSPerfMon::DrawCalls},
			{"readbacks", GSPerfMon::Readbacks},
			{"swizzle", GSPerfMon::Swizzle},
			{"unswizzle", GSPerfMon::Unswizzle},
			{"texture_copies", GSPerfMon::TextureCopies},
			{"texture_uploads", GSPerfMon::TextureUploads},
			{"barriers", GSPerfMon::Barriers},
			{"render_passes", GSPerfMon::RenderPasses},
		};
		c.out.beginObject("gs");
		for (const auto& [name, counter] : counters)
			c.out.field(name, g_perfmon.Get(counter));
		c.out.endObject();
		return true;
	}

	static constexpr Command s_commands[] = {
		{"ping", cmdPing, Needs::Nothing},
		{"status", cmdStatus, Needs::Nothing},
		{"pad_set", cmdPadSet, Needs::VM, true},
		{"pad_release", cmdPadRelease, Needs::VM, true},
		{"pad_press", cmdPadPress, Needs::VM, true},
		{"screenshot", cmdScreenshot},
		{"save_state", cmdSaveState, Needs::VM, true},
		{"load_state", cmdLoadState, Needs::VM, true},
		{"reload_cheats", cmdReloadCheats, Needs::VM, true},
		{"set_setting", cmdSetSetting, Needs::VM, true},
		{"perf", cmdPerf},
	};
	constinit const std::span<const Command> machineCommands = s_commands;
} // namespace DebugServer
