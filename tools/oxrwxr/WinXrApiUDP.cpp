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
#include <algorithm>
#include <chrono>
#include <charconv>
#include <cmath>
#include <cstring>
#include <utility>

WinXrApiUDP::WinXrApiUDP()
{
	WSADATA wsaData;
	started = WSAStartup(MAKEWORD(2, 2), &wsaData) == 0;
	if (!started) return;
	udpSocket = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
	if (!HasSocket()) return;

	sockaddr_in local{};
	local.sin_family = AF_INET;
	local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	local.sin_port = htons(7872);
	u_long nonblocking = 1;
	if (bind(udpSocket, reinterpret_cast<sockaddr*>(&local), sizeof(local)) == SOCKET_ERROR ||
	    ioctlsocket(udpSocket, FIONBIO, &nonblocking) == SOCKET_ERROR) {
		closesocket(udpSocket);
		udpSocket = INVALID_SOCKET;
	}
}

WinXrApiUDP::~WinXrApiUDP()
{
	if (HasSocket()) closesocket(udpSocket);
	if (started) WSACleanup();
}

void WinXrApiUDP::SendData(const std::string& data)
{
	if (!HasSocket()) return;
	sockaddr_in host{};
	host.sin_family = AF_INET;
	host.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	host.sin_port = htons(7278);
	sendto(udpSocket, data.data(), static_cast<int>(data.size()), 0,
	       reinterpret_cast<sockaddr*>(&host), sizeof(host));
}

// A host that was asked for XrAPI 0.7 starts its tracking packet with these bytes and sends the
// values as little-endian floats and ints; anything else is the space-separated text of 0.6
static const char kBinaryMagic[4] = { 'W', 'X', 'R', 7 };
static const char kDisplayMagic[4] = { 'W', 'X', 'R', 8 };
static const int kMaxPoses = 256;
static_assert(sizeof(WxrHostPose) == 64);
static const int kHeaderBytes = sizeof(kBinaryMagic) + 12 * sizeof(float) + 4 * sizeof(int32_t);
static const int kPacketBytes = kHeaderBytes + kMaxPoses * (sizeof(WxrHostPose) + 1) + sizeof(WxrDisplay);

namespace {

// Parse legacy text without depending on the locale the game has set.
struct TextReader {
	const char* p;
	const char* end;
	bool ok = true;

	bool Token(const char*& b, const char*& e)
	{
		while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n' || *p == '\0')) p++;
		if (!ok || p >= end) {
			ok = false;
			return false;
		}
		b = p;
		while (p < end && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n' && *p != '\0') p++;
		e = p;
		return true;
	}

	float Float()
	{
		const char *b, *e;
		float value = 0;
		if (!Token(b, e)) return 0;
		if (b < e && *b == '+') b++;
		const auto parsed = std::from_chars(b, e, value);
		if (parsed.ec != std::errc() || parsed.ptr != e || !std::isfinite(value)) {
			ok = false;
			return 0;
		}
		return value;
	}

	int Int()
	{
		const char *b, *e;
		int value = 0;
		if (!Token(b, e)) return 0;
		if (b < e && *b == '+') b++;
		const auto parsed = std::from_chars(b, e, value);
		if (parsed.ec != std::errc() || parsed.ptr != e) {
			ok = false;
			return 0;
		}
		return value;
	}
};

bool ParseText(const char* buffer, int length, WxrHostState& out)
{
	TextReader in{ buffer, buffer + length };
	const char *b, *e;
	in.Token(b, e); // client name

	for (float& f : out.floats) f = in.Float();
	out.frameId = in.Int();
	out.recenterId = in.Int();

	// One T or F per button; anything else in the token is skipped
	std::fill_n(out.buttons, 19, false);
	int button = 0;
	if (in.Token(b, e)) {
		for (; b < e && button < 19; b++) {
			if (*b == 'T' || *b == 'F') out.buttons[button++] = *b == 'T';
		}
	}

	int count = in.Int();
	if (count < 0 || count > kMaxPoses) return false;
	for (int i = 0; i < count; i++) {
		WxrHostPose pose;
		pose.space = in.Int();
		pose.baseSpace = in.Int();
		for (float& f : pose.pose) f = in.Float();
		for (float& f : pose.velocity) f = in.Float();
		out.poses.push_back(pose);
	}
	return in.ok;
}

bool ValidEye(const WxrDisplay::Eye& eye)
{
	for (float value : eye.position) if (!std::isfinite(value)) return false;
	for (float value : eye.fov) if (!std::isfinite(value)) return false;
	float norm = 0;
	for (float value : eye.orientation) norm += value * value;
	return std::abs(norm - 1) < 0.02f && eye.fov[0] < eye.fov[1] && eye.fov[2] > eye.fov[3];
}

bool ParseBinary(const char* buffer, int length, WxrHostState& out)
{
	if (length < kHeaderBytes) return false;
	const char* p = buffer + sizeof(kBinaryMagic);
	auto read = [&](auto& value) {
		memcpy(&value, p, sizeof(value));
		p += sizeof(value);
	};
	read(out.floats);
	for (float value : out.floats) if (!std::isfinite(value)) return false;
	read(out.frameId);
	read(out.recenterId);
	uint32_t buttons;
	read(buttons);
	for (int i = 0; i < 19; i++) out.buttons[i] = (buttons >> i) & 1;

	int32_t count;
	read(count);
	if (count < 0 || count > kMaxPoses || length - kHeaderBytes < count * static_cast<int>(sizeof(WxrHostPose))) return false;
	out.poses.resize(count);
	for (auto& pose : out.poses) {
		read(pose);
		for (float value : pose.pose) if (!std::isfinite(value)) return false;
		for (float value : pose.velocity) if (!std::isfinite(value)) return false;
		if (pose.velocity[0] < 0 || pose.velocity[0] > 3) return false;
	}

	const auto remaining = static_cast<size_t>(buffer + length - p);
	if (remaining >= sizeof(kDisplayMagic) && !memcmp(p, kDisplayMagic, sizeof(kDisplayMagic))) {
		if (remaining < sizeof(WxrDisplay)) return false;
		auto& display = out.display;
		read(display);
		if (display.flags & WxrDisplay::Locations) {
			if (remaining - sizeof(display) < out.poses.size()) return false;
			out.locations.assign(p, p + count);
		}
		if ((display.flags & WxrDisplay::Eyes) && (!ValidEye(display.eyes[0]) || !ValidEye(display.eyes[1])))
			display.flags &= ~WxrDisplay::Eyes;
		if (!(display.width > 0 && display.height > 0 && std::isfinite(display.width) && std::isfinite(display.height)))
			display.flags &= ~WxrDisplay::Bounds;
	}
	return true;
}

} // namespace

// Consume queued datagrams on the requesting thread. Some games enter OpenXR
// from DllMain where starting or joining a receiver thread can block the loader.
void WinXrApiUDP::ReadPending()
{
	char buffer[kPacketBytes];
	for (;;) {
		const int length = recv(udpSocket, buffer, sizeof(buffer), 0);
		if (length == SOCKET_ERROR) break;
		if (!length) continue;
		scratch.display = {};
		scratch.poses.clear();
		scratch.locations.clear();
		if (static_cast<size_t>(length) >= sizeof(kBinaryMagic) && !memcmp(buffer, kBinaryMagic, sizeof(kBinaryMagic))) {
			if (!ParseBinary(buffer, length, scratch)) continue;
		} else {
			if (!ParseText(buffer, length, scratch)) continue;
		}
		std::swap(state, scratch);
		hasState = true;
		lastPacketMs = GetTickCount64();
	}
}

WxrDisplay WinXrApiUDP::GetDisplay()
{
	std::lock_guard<std::mutex> lock(mtx);
	if (!hasState && HasSocket()) ReadPending();
	return state.display;
}

bool WinXrApiUDP::GetState(WxrHostState& out, int64_t lastDisplayTime)
{
	if (!HasSocket()) return false;
	std::lock_guard<std::mutex> lock(mtx);
	using namespace std::chrono;
	ReadPending();

	// The host starts streaming after the first state message. Repeat that
	// handshake if the app started before the listener was ready. Once paced
	// by native display time, wait at most one period for a fresh snapshot.
	const auto deadline = steady_clock::now() +
		(hasState && state.display.timed() ? nanoseconds(state.display.period) : seconds(10));
	while (!hasState || (state.display.timed() && state.display.displayTime == lastDisplayTime)) {
		auto remaining = duration_cast<microseconds>(deadline - steady_clock::now());
		if (remaining.count() <= 0) break;
		timeval timeout{0, static_cast<long>(std::min(remaining, microseconds(250000)).count())};
		fd_set readable;
		FD_ZERO(&readable);
		FD_SET(udpSocket, &readable);
		int n = select(0, &readable, nullptr, nullptr, &timeout);
		if (n == SOCKET_ERROR) return false;
		if (n > 0) ReadPending();
		else if (!hasState) SendData("0 0 2 0");
	}
	if (!hasState) return false;
	out = state;
	// One missing display tick can be ordinary jitter. After a full state
	// heartbeat without a packet, stop reporting stale hands or stuck buttons.
	if (GetTickCount64() - lastPacketMs >= HeartbeatMs) {
		std::fill_n(out.buttons, 19, false);
		std::fill_n(out.floats, 8, 0.0f);
		out.poses.clear();
		out.locations.clear();
		out.display.flags &= ~(WxrDisplay::Render | 0xffff0000u);
	}
	return true;
}
