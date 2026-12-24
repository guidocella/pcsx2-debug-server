// SPDX-FileCopyrightText: 2026 PS2Recomp Debug Bridge
// SPDX-License-Identifier: GPL-3.0+
//
// A debugging API for scripts on top of PCSX2's DebugInterface and CBreakPoints: newline-delimited JSON over TCP on
// 127.0.0.1:21512. The protocol is documented in the README. This is all that the rest of PCSX2 uses of it.

#pragma once

#include "common/Pcsx2Types.h"

#include <string_view>

namespace DebugServer
{
	// Called on the CPU thread when it starts and before it ends.
	void Start();
	void Stop();

	// Whether a client is connected, or sent a request in the last PCSX2_DEBUG_SERVER_LINGER seconds (scripts connect
	// once per command). Meanwhile the user is in another window, so the game is muted and doesn't pause on focus loss.
	bool HasClients();

	// Records a hit of a breakpoint or watchpoint that logs, for get_log. address is the breakpoint's, or the start of
	// the watchpoint's range. Called on the CPU thread.
	void OnInstrumentationLog(bool iop, std::string_view message, u32 address, bool watchpoint);
} // namespace DebugServer
