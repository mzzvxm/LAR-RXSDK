// Messages of the title's own over the online relay (the MCLA client in
// src/xam/mcla_online.cpp). The SDK only carries them: message types
// kTitleMessageFirst..kTitleMessageLast of the relay protocol go out on the
// client's control socket, and the ones the relay sends back are handed to the
// title. What is in them is between the title and its relay.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>

#include <rex/platform.h>

namespace rex::xam {

constexpr uint8_t kTitleMessageFirst = 50;
constexpr uint8_t kTitleMessageLast = 59;
constexpr size_t kTitleMessageMaxBody = 1024;

// Called on the client's receive thread with the body that follows the protocol
// header. It must only store what it needs and return.
using TitleMessageHandler = void (*)(void* context, uint8_t type, const uint8_t* body, size_t len);

// One handler; nullptr removes it. When this returns, the handler set before is
// no longer running and will not be called again.
REX_XAM_API void SetTitleMessageHandler(TitleMessageHandler handler, void* context);

// False when the type or size is out of range, or the client has no relay that
// answered it (offline, or the server never answered). Any thread.
REX_XAM_API bool SendTitleMessage(uint8_t type, const void* body, size_t len);

// Leaves the relay cleanly: the server drops this player as a peer at once and the client's
// connection and its threads stop. The title's own sockets are not touched; the next online use
// starts the client again. Any thread.
REX_XAM_API void LeaveOnline();

// Match EncodeRoomMarker in rooms_protocol.h: capability in bit 0,
// intent in bits 1 and 2. Map the game's 0/1/2 intents by name. Casting
// pending (1) to this enum selects kOpen and opens the gate.
// kClear omits the property. Unknown values are treated as pending.
enum class RoomIntent : uint32_t {
  kClear = 0,
  kOpen = 1,
  kProtectedPending = 3,
  kProtectedActive = 5,
};

struct RoomGateStatus {
  bool closed;
  uint64_t dropped;
};

// Both settings survive reconnects. Shutdown clears them. Pass nullopt
// to omit the version. Each intent call resets the delivery counter.
REX_XAM_API void SetOnlineVersion(std::optional<uint32_t> version);
REX_XAM_API void SetRoomIntent(RoomIntent intent);
REX_XAM_API RoomGateStatus GetRoomGateStatus();

// The title's word that the server still answers but no longer knows this
// player, although the title has just introduced itself to it again. The client
// then connects with a new socket, under the same limits as after silence: not
// soon after the last connect, and not while relayed packets still arrive. Any
// thread.
REX_XAM_API void ReportUnknownToServer();

// Lets the title add bytes of its own behind a game datagram that is about to
// go to the relay. `data` holds `len` bytes with room for `capacity`; the return
// value is the new length, from len to capacity, and any other value leaves the
// datagram as it was. The bytes already there must not be changed. The relay
// forwards what it is given, so the game at the other end receives the added
// bytes too: its title has to take them off, and only datagrams for games whose
// title does that may be lengthened. dest_vip is 0 for a broadcast. Called on the
// game's sending threads. nullptr, the default, sends every datagram unchanged.
// Unlike SetTitleMessageHandler, a change does not wait for a call in progress:
// the function and what it uses must stay valid.
using RelayTrailer = uint16_t (*)(uint32_t dest_vip, uint16_t port, uint8_t* data, uint16_t len,
                                  uint16_t capacity);
REX_XAM_API void SetRelayTrailer(RelayTrailer trailer);

// Resolves the server's name to an IPv4 address in network byte order; false when
// it cannot, and the client asks again later. The default is getaddrinfo. The
// client calls it on whichever thread made it connect, so a title that must not
// wait for a lookup sets its own. nullptr restores the default.
using HostResolver = bool (*)(const char* host, uint32_t* ipv4_network_order);
REX_XAM_API void SetHostResolver(HostResolver resolver);

// A second UDP port some servers also answer on, for networks that drop the
// first. `first` is asked at once; `second` (0: there is none) is asked as well
// when `first` has given no answer for `second_after_ms`. The client stays on
// whichever answers first.
struct ServerPorts {
  uint16_t first = 0;
  uint16_t second = 0;
  uint32_t second_after_ms = 0;
};
// Which ports to try for the configured server, `port` being the configured one.
using ServerPortChooser = ServerPorts (*)(const char* host, uint16_t port);
// A port answered. `in_use`: the client stays on it. False: the other one had
// already answered.
using ServerPortAnswered = void (*)(const char* host, uint16_t port, bool in_use);
// Both run while the client holds its lock: they must be quick and must not call
// back into it. nullptr, the default, asks the configured port alone.
REX_XAM_API void SetServerPorts(ServerPortChooser chooser, ServerPortAnswered answered);

}  // namespace rex::xam
