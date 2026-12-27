/*
 * Copyright (C) 2024-2026 WinlatorXR
 *
 * This file is part of WinlatorXR.
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include "WinXrApiUDP.h"
#include <cmath>
#include <cstring>
#include <locale>
#include <sstream>

WinXrApiUDP::WinXrApiUDP() {
	WSADATA data;
	started = WSAStartup(MAKEWORD(2, 2), &data) == 0;
	if (!started) return;
	udpSendSocket = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
	udpSocket = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
	if (!HasSocket()) return;

	sockaddr_in addr{};
	addr.sin_family = AF_INET;
	addr.sin_port = htons(7872);
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	u_long nonblocking = 1;
	if (bind(udpSocket, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR ||
		ioctlsocket(udpSocket, FIONBIO, &nonblocking) == SOCKET_ERROR) {
		closesocket(udpSocket);
		udpSocket = INVALID_SOCKET;
	}
}

WinXrApiUDP::~WinXrApiUDP() {
	if (HasSocket()) closesocket(udpSocket);
	if (udpSendSocket != INVALID_SOCKET) closesocket(udpSendSocket);
	if (started) WSACleanup();
}

void WinXrApiUDP::SendData(const std::string& message) const {
	if (udpSendSocket == INVALID_SOCKET) return;
	sockaddr_in addr{};
	addr.sin_family = AF_INET;
	addr.sin_port = htons(7278);
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	sendto(udpSendSocket, message.data(), (int)message.size(), 0, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
}

namespace {
constexpr int kMaxPoses = 256;

bool ParseText(const char* buffer, int length, WxrHostState& out) {
	std::istringstream in(std::string(buffer, length));
	in.imbue(std::locale::classic());
	std::string name, buttons;
	in >> name;
	for (float& f : out.floats) in >> f;
	in >> out.frameId >> out.recenterId >> buttons;
	unsigned index = 0;
	for (char c : buttons)
		if ((c == 'T' || c == 'F') && index < 19) out.buttons[index++] = c == 'T';
	int count;
	if (!(in >> count) || count < 0 || count > kMaxPoses) return false;
	out.poses.resize(count);
	for (auto& pose : out.poses) {
		in >> pose.space >> pose.baseSpace;
		for (float& f : pose.pose) in >> f;
		for (float& f : pose.velocity) in >> f;
	}
	return !in.fail();
}

bool ParsePacket(const char* buffer, int length, WxrHostState& out) {
	if (length < 4 || memcmp(buffer, "WXR\x07", 4))
		return ParseText(buffer, length, out);
	// All fields are little-endian. memcpy also handles the unaligned
	// 64-bit timing values after WXR7's 68-byte prefix and pose array.
	constexpr int prefix = 68;
	static_assert(sizeof(WxrHostPose) == 64 && sizeof(int) == 4);
	if (length < prefix) return false;
	memcpy(out.floats, buffer + 4, sizeof(out.floats));
	memcpy(&out.frameId, buffer + 52, 4);
	memcpy(&out.recenterId, buffer + 56, 4);
	uint32_t buttons, count;
	memcpy(&buttons, buffer + 60, 4);
	memcpy(&count, buffer + 64, 4);
	for (int i = 0; i < 19; ++i) out.buttons[i] = (buttons >> i) & 1;
	if (count > kMaxPoses || count > (length - prefix) / sizeof(WxrHostPose)) return false;
	out.poses.resize(count);
	const size_t bytes = count * sizeof(WxrHostPose);
	if (bytes) memcpy(out.poses.data(), buffer + prefix, bytes);

	auto& d = out.display;
	const auto* tail = buffer + prefix + bytes;
	if (size_t(length - prefix) >= bytes + sizeof(d) && !memcmp(tail, "WXR\x08", 4)) {
		memcpy(&d, tail, sizeof(d));
		for (const auto& eye : d.eyes) {
			for (float value : eye)
				if (!std::isfinite(value)) d.flags &= ~WxrDisplay::Eyes;
			const float norm = eye[3]*eye[3] + eye[4]*eye[4] + eye[5]*eye[5] + eye[6]*eye[6];
			if (norm < 0.99f || norm > 1.01f || !(eye[7] < eye[8]) || !(eye[10] < eye[9]))
				d.flags &= ~WxrDisplay::Eyes;
		}
		if (!(d.width > 0 && d.height > 0) || !std::isfinite(d.width) || !std::isfinite(d.height))
			d.flags &= ~WxrDisplay::Bounds;
		if (d.predicted <= 0 || d.period < 1000000 || d.period > 1000000000)
			d.flags &= ~(WxrDisplay::Timing | WxrDisplay::Lead);
		if (d.lead < -1000000000 || d.lead > 1000000000)
			d.flags &= ~WxrDisplay::Lead;
	}
	return true;
}
} // namespace

// Poll from the calling thread. Games can initialize inside DllMain, where
// waiting for a reader thread to start (or finish at unload) would deadlock.
void WinXrApiUDP::Receive(int timeoutMs) {
	if (timeoutMs) {
		fd_set sockets;
		FD_ZERO(&sockets);
		FD_SET(udpSocket, &sockets);
		timeval timeout{timeoutMs / 1000, (timeoutMs % 1000) * 1000};
		if (select(0, &sockets, nullptr, nullptr, &timeout) <= 0) return;
	}

	char packet[68 + kMaxPoses * sizeof(WxrHostPose) + sizeof(WxrDisplay)];
	for (;;) {
		const int bytes = recv(udpSocket, packet, sizeof(packet), 0);
		if (bytes <= 0) break;
		scratch.display = {};
		memset(scratch.buttons, 0, sizeof(scratch.buttons));
		if (!ParsePacket(packet, bytes, scratch)) continue;
		LARGE_INTEGER now;
		QueryPerformanceCounter(&now);
		scratch.receivedCounter = now.QuadPart;
		// Retain only the last known optics, never stale tracking or timing.
		if (scratch.display.extended() && !(scratch.display.flags & WxrDisplay::Eyes) &&
			(state.display.flags & WxrDisplay::Eyes)) {
			memcpy(scratch.display.eyes, state.display.eyes, sizeof(state.display.eyes));
			scratch.display.flags |= WxrDisplay::Eyes;
		}
		std::swap(state, scratch);
		hasState = true;
	}
}

bool WinXrApiUDP::GetState(WxrHostState& out, int64_t lastDisplayTime) {
	if (!HasSocket()) return false;
	std::lock_guard<std::mutex> lock(mtx);
	Receive(0);
	// At startup the host may not have been listening to the first handshake.
	for (int i = 0; !hasState && i < 20; ++i) {
		Receive(250);
		if (!hasState) SendData("0 0 2 0");
	}
	if (!hasState) return false;
	if (lastDisplayTime && state.display.predicted == lastDisplayTime &&
		(state.display.flags & WxrDisplay::Timing)) {
		// Avoid returning the same host prediction twice. A stalled host
		// still yields control after one display interval.
		Receive((int)((state.display.period + 999999) / 1000000));
	}
	out = state;
	return true;
}

WxrDisplay WinXrApiUDP::GetDisplay() {
	std::lock_guard<std::mutex> lock(mtx);
	if (HasSocket()) Receive(0);
	return state.display;
}
