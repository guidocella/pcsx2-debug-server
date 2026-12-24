// SPDX-FileCopyrightText: 2026 PS2Recomp Debug Bridge
// SPDX-License-Identifier: GPL-3.0+
//
// The TCP server: a thread that accepts clients, and one per client that answers its requests in order.

#ifdef _WIN32
#include "common/RedtapeWindows.h"
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")
using Socket = SOCKET;
static constexpr Socket NO_SOCKET = INVALID_SOCKET;
static constexpr int SEND_FLAGS = 0;
static constexpr int SHUT_RDWR = SD_BOTH;
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>
using Socket = int;
static constexpr Socket NO_SOCKET = -1;
static constexpr int SEND_FLAGS = MSG_NOSIGNAL;
static int closesocket(Socket s) { return close(s); }
#endif

#include "DebugServer.h"
#include "Commands.h"

#include "DebugTools/SymbolImporter.h"
#include "Host.h"
#include "SPU2/spu2.h"

#include "common/Console.h"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <mutex>
#include <set>
#include <thread>

namespace DebugServer
{
	static constexpr int DEFAULT_PORT = 21512;
	static constexpr size_t MAX_REQUEST = 16 * 1024 * 1024;

	static std::thread s_thread;
	static std::atomic<bool> s_running{false};
	static std::mutex s_clientsMutex;
	static std::set<Socket> s_clients;
	static std::mutex s_exclusiveMutex; // held by the command with Command::exclusive that is running

	// ------------------------------------------------------------ Requests

	static const Command* findCommand(std::string_view name)
	{
		for (const auto& commands : {breakpointCommands, executionCommands, machineCommands, memoryCommands})
		{
			for (const Command& command : commands)
			{
				if (name == command.name)
					return &command;
			}
		}
		return nullptr;
	}

	static bool runCommand(Context& c)
	{
		const std::string name = c.req.str("cmd");
		const Command* command = findCommand(name);
		if (!command)
			return c.fail("unknown command '" + name + "'");

		std::unique_lock lock(s_exclusiveMutex, std::defer_lock);
		if (command->exclusive)
			lock.lock();
		if (command->needs != Needs::Nothing && !c.cpu->isAlive())
			return c.fail("no VM running: boot a game or the BIOS in PCSX2 first");
		if (command->needs == Needs::Pause && !c.cpu->isCpuPaused())
			return c.fail("the VM must be paused (use pause first)");
		return command->handler(c);
	}

	// Returns the reply.
	static std::string handleRequest(const Request& request, std::string error)
	{
		const std::string cpu = request.str("cpu", "ee");
		const auto begin = [&request](JsonWriter& out) {
			out.beginObject();
			if (const rapidjson::Value* id = request.find("id"))
				out.field("id", *id);
		};

		if (error.empty() && cpu != "ee" && cpu != "iop")
			error = "'cpu' must be ee or iop";
		if (error.empty())
		{
			JsonWriter out;
			begin(out);
			const bool iop = cpu == "iop";
			Context c{request, debugInterface(iop), iop ? BREAKPOINT_IOP : BREAKPOINT_EE, out, error};
			if (runCommand(c))
			{
				out.field("ok", true);
				out.endObject();
				return std::string(out.result());
			}
		}

		// Without the fields that the command may have written before it failed
		JsonWriter out;
		begin(out);
		out.field("ok", false);
		out.field("error", error);
		out.endObject();
		return std::string(out.result());
	}

	// ------------------------------------------------------------ Whether there are clients

	static int s_lingerSeconds = 600;
	static std::atomic<s64> s_lastRequestMs{INT64_MIN / 2};

	static s64 nowMs()
	{
		using namespace std::chrono;
		return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
	}

	bool HasClients()
	{
		{
			std::lock_guard lock(s_clientsMutex);
			if (!s_clients.empty())
				return true;
		}
		return nowMs() - s_lastRequestMs.load() < s_lingerSeconds * s64{1000};
	}

	// Mutes the game while there are clients. Called regularly by the server's thread.
	static void updateMute()
	{
		static bool s_muted = false;
		const bool mute = HasClients();
		if (mute != s_muted)
		{
			s_muted = mute;
			Host::RunOnCPUThread([mute] { SPU2::SetSilenced(mute); });
		}
	}

	// ------------------------------------------------------------ Sockets

	static bool sendAll(Socket socket, std::string_view data)
	{
		while (!data.empty())
		{
			const auto sent = send(socket, data.data(), static_cast<int>(std::min<size_t>(data.size(), 1 << 20)), SEND_FLAGS);
			if (sent <= 0)
				return false;
			data.remove_prefix(sent);
		}
		return true;
	}

	static bool answer(Socket socket, std::string_view line)
	{
		Request request;
		std::string error;
		request.parse(line, error);
		const bool sent = sendAll(socket, handleRequest(request, std::move(error)) + '\n');
		// For scripts that only read something and shouldn't leave the game muted.
		if (request.boolean("linger", true))
			s_lastRequestMs.store(nowMs());
		return sent;
	}

	static void serveClient(Socket socket)
	{
		std::string buffer;
		char chunk[8192];
		bool ok = true;
		while (ok && s_running.load())
		{
			const auto received = recv(socket, chunk, sizeof(chunk), 0);
			if (received <= 0)
				break;
			buffer.append(chunk, received);

			size_t start = 0, end;
			while (ok && (end = buffer.find('\n', start)) != std::string::npos)
			{
				const std::string_view line(buffer.data() + start, end - start);
				if (line.find_first_not_of(" \t\r") != std::string_view::npos)
					ok = answer(socket, line);
				start = end + 1;
			}
			buffer.erase(0, start);
			ok &= buffer.size() <= MAX_REQUEST;
		}

		std::lock_guard lock(s_clientsMutex);
		s_clients.erase(socket);
		closesocket(socket);
	}

	static Socket listenOn(int port)
	{
		const Socket socket = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
		if (socket == NO_SOCKET)
			return NO_SOCKET;
		const int on = 1;
		setsockopt(socket, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&on), sizeof(on));
		sockaddr_in address = {};
		address.sin_family = AF_INET;
		address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		address.sin_port = htons(static_cast<u16>(port));
		if (bind(socket, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 || listen(socket, 4) != 0)
		{
			closesocket(socket);
			return NO_SOCKET;
		}
		return socket;
	}

	static void serve(int port)
	{
		const Socket listener = listenOn(port);
		if (listener == NO_SOCKET)
		{
			Console.Error("[DebugServer] Failed to listen on 127.0.0.1:%d", port);
			return;
		}
		Console.WriteLn("[DebugServer] Listening on 127.0.0.1:%d", port);

		bool hadClient = false;
		while (s_running.load())
		{
			updateMute();
			// With a timeout, to notice Stop() and the end of the linger
			fd_set sockets;
			FD_ZERO(&sockets);
			FD_SET(listener, &sockets);
			timeval timeout = {0, 250000};
			if (select(static_cast<int>(listener) + 1, &sockets, nullptr, nullptr, &timeout) <= 0)
				continue;
			const Socket client = accept(listener, nullptr, nullptr);
			if (client == NO_SOCKET)
				continue;
			const int on = 1;
			setsockopt(client, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&on), sizeof(on));

			// Like opening the Qt debugger: import the ELF's symbols and scan for functions, as set in Settings > Debug >
			// Analysis. After the first call the importer analyses the ELFs booted later by itself, while another one would
			// analyse the same ELF again.
			if (!hadClient)
				Host::RunOnCPUThread([] { R5900SymbolImporter.OnDebuggerOpened(); });
			hadClient = true;

			{
				std::lock_guard lock(s_clientsMutex);
				s_clients.insert(client);
			}
			// Not joined: it can be waiting for the CPU thread, which calls Stop().
			std::thread(serveClient, client).detach();
		}
		closesocket(listener);
	}

	static int environmentInt(const char* name, int def)
	{
		const char* value = std::getenv(name);
		return value ? std::atoi(value) : def;
	}

	void Start()
	{
		if (s_running.exchange(true))
			return;
#ifdef _WIN32
		WSADATA data;
		WSAStartup(MAKEWORD(2, 2), &data);
#endif
		s_lingerSeconds = environmentInt("PCSX2_DEBUG_SERVER_LINGER", s_lingerSeconds);
		s_thread = std::thread(serve, environmentInt("PCSX2_DEBUG_SERVER_PORT", DEFAULT_PORT));
	}

	void Stop()
	{
		if (!s_running.exchange(false))
			return;
		s_thread.join();
		// End the recv() of the clients' threads, which close the sockets.
		std::lock_guard lock(s_clientsMutex);
		for (const Socket socket : s_clients)
			shutdown(socket, SHUT_RDWR);
	}
} // namespace DebugServer
