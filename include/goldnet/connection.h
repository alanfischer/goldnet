#pragma once
//
// A session over raw datagrams, set up the way GoldSrc set one up: connectionless packets for the
// handshake, then the host's own packets. Engine- and socket-free like the rest of goldnet: the host
// passes in each datagram it receives, and sends the ones the Listener or Connector hands it.
//
// A control packet starts with CONTROL_BYTE. Anything else is data and passes through untouched, so
// goldnet's snapshot and uplink packets, which start with WIRE_VERSION, need no framing.
//
//   challenge request  C->S  FF 01 u32 salt, u32 0 (padding: no bigger an answer than the ask)
//   challenge          S->C  FF 02 u32 salt, u32 challenge
//   connect            C->S  FF 03 u32 salt, u32 challenge, u8 version, uvarint len, info
//   accept             S->C  FF 04 u32 salt, u32 peer id
//   reject             S->C  FF 05 u32 salt, u8 refusal, u8 server version, uvarint len, text
//   disconnect         both  FF 06 u32 salt, uvarint len, text
//   keepalive          both  FF 07
//
// The salt is the client's, new for each attempt; every reply echoes it, so a client ignores
// answers meant for an attempt it abandoned, and a server tells a restarted client at the same
// address from the one it already has. The challenge is a keyed hash of the address and a time
// window, so the server holds nothing for an address until it has proved it receives there, and a
// forged source address can't be made a target for snapshots. Control packets carry no version:
// keep their layout fixed, so a mismatched client still learns why it was refused.
//
#include "codec.h"
#include "buffer.h"
#include "protocol.h"

#include <cstdint>
#include <functional>
#include <random>
#include <string>
#include <unordered_map>
#include <vector>

namespace goldnet {

static const uint8_t CONTROL_BYTE = 0xFF;
static_assert(WIRE_VERSION != CONTROL_BYTE, "a data packet's first byte must never read as control");

enum ControlType : uint8_t {
	CTL_CHALLENGE_REQUEST = 1,
	CTL_CHALLENGE = 2,
	CTL_CONNECT = 3,
	CTL_ACCEPT = 4,
	CTL_REJECT = 5,
	CTL_DISCONNECT = 6,
	CTL_KEEPALIVE = 7,
};

// Why a connection attempt failed.
enum class Refusal : uint8_t {
	NO_ANSWER = 0, // nothing came back before CONNECT_TIMEOUT_MS
	FULL = 1,      // the server has max_peers
	VERSION = 2,   // a different WIRE_VERSION; the reject says the server's
	REFUSED = 3,   // the server isn't taking new connections
	REJECTED = 4,  // the server's host turned the connect's info down; the text says why
};

// How a session that was up came to an end.
enum class Ending : uint8_t {
	TIMED_OUT = 0, // nothing heard for the timeout
	CLOSED = 1,    // the other end said disconnect; its text, if any, says why
	REPLACED = 2,  // server: the same address connected again with a new salt
};

static const uint32_t CONNECT_RETRY_MS = 500;
static const uint32_t CONNECT_TIMEOUT_MS = 10000;
// Long enough to sit out a client that blocks its main loop loading a map.
static const uint32_t SESSION_TIMEOUT_MS = 30000;
// Sent only when nothing else has gone to the other end for this long.
static const uint32_t KEEPALIVE_MS = 1000;
// A challenge is good for this window and the one after it.
static const uint32_t CHALLENGE_WINDOW_MS = 10000;
// A disconnect is unreliable, so it goes this many times, as GoldSrc's did.
static const int DISCONNECT_COPIES = 3;

inline uint64_t mix64(uint64_t p_x) {
	p_x += 0x9E3779B97F4A7C15ULL;
	p_x = (p_x ^ (p_x >> 30)) * 0xBF58476D1CE4E5B9ULL;
	p_x = (p_x ^ (p_x >> 27)) * 0x94D049BB133111EBULL;
	return p_x ^ (p_x >> 31);
}

inline bool is_control(const uint8_t *p_data, size_t p_size) {
	return p_size >= 1 && p_data[0] == CONTROL_BYTE;
}

inline void put_text(Writer &w, const std::string &p_text) {
	put_uvarint(&w, (uint32_t)p_text.size());
	w.put_data((const uint8_t *)p_text.data(), p_text.size());
}

inline std::string get_text(Reader &r) {
	const uint32_t len = get_uvarint(&r);
	const uint8_t *p = r.get_data(len);
	return p ? std::string((const char *)p, len) : std::string();
}

// The server side. Addr is the host's address type: copyable, comparable with ==, and hashed by
// AddrHash. A Host provides:
//
//   void send(const Addr &to, const uint8_t *data, size_t size)
//   std::string admit(const Addr &from, const uint8_t *info, size_t size)  // "" accepts; else why not
//   void connected(int32_t peer, const Addr &addr)
//   void data(int32_t peer, const uint8_t *data, size_t size)
//   void disconnected(int32_t peer, Ending how, const std::string &text)
template <class Addr, class AddrHash = std::hash<Addr>>
class Listener {
public:
	struct Session {
		Addr addr;
		uint32_t salt = 0;
		uint32_t last_heard = 0;
		uint32_t last_sent = 0;
	};

	explicit Listener(uint64_t p_secret = 0) {
		if (p_secret == 0) {
			std::random_device rd;
			p_secret = ((uint64_t)rd() << 32) ^ rd();
		}
		secret_ = p_secret;
		rng_.seed(mix64(p_secret));
	}

	void set_max_peers(int p_max) { max_peers_ = p_max; }
	int max_peers() const { return max_peers_; }
	void set_refuse_new(bool p_refuse) { refuse_new_ = p_refuse; }
	bool refuse_new() const { return refuse_new_; }
	void set_timeout_ms(uint32_t p_ms) { timeout_ms_ = p_ms; }
	uint32_t timeout_ms() const { return timeout_ms_; }
	// The version connects must carry. WIRE_VERSION unless a test needs a mismatch.
	void set_version(uint8_t p_version) { version_ = p_version; }

	bool has(int32_t p_peer) const { return sessions_.count(p_peer) != 0; }
	const Session *session(int32_t p_peer) const {
		auto it = sessions_.find(p_peer);
		return it == sessions_.end() ? nullptr : &it->second;
	}
	std::vector<int32_t> peers() const {
		std::vector<int32_t> out;
		for (const auto &kv : sessions_) {
			out.push_back(kv.first);
		}
		return out;
	}

	template <class Host>
	void receive(const Addr &p_from, const uint8_t *p_data, size_t p_size, Host &p_host, uint32_t p_now) {
		if (p_size == 0) {
			return;
		}
		auto by = by_addr_.find(p_from);
		const int32_t peer = by == by_addr_.end() ? 0 : by->second;
		if (!is_control(p_data, p_size)) {
			if (peer != 0) {
				sessions_[peer].last_heard = p_now;
				p_host.data(peer, p_data, p_size);
			}
			return;
		}
		if (p_size < 2) {
			return;
		}
		Reader r(p_data + 2, p_size - 2);
		switch (p_data[1]) {
			case CTL_CHALLENGE_REQUEST: {
				const uint32_t salt = r.get_u32();
				r.get_u32();
				if (r.failed()) {
					return;
				}
				Writer w;
				w.put_u8(CONTROL_BYTE);
				w.put_u8(CTL_CHALLENGE);
				w.put_u32(salt);
				w.put_u32(challenge(p_from, p_now / CHALLENGE_WINDOW_MS));
				p_host.send(p_from, w.data(), w.size());
			} break;
			case CTL_CONNECT: {
				const uint32_t salt = r.get_u32();
				const uint32_t ch = r.get_u32();
				const uint8_t version = r.get_u8();
				const uint32_t info_len = get_uvarint(&r);
				const uint8_t *info = r.get_data(info_len);
				if (r.failed()) {
					return;
				}
				const uint32_t window = p_now / CHALLENGE_WINDOW_MS;
				if (ch != challenge(p_from, window) && (window == 0 || ch != challenge(p_from, window - 1))) {
					return; // not proven to receive at this address: say nothing
				}
				if (peer != 0) {
					Session &s = sessions_[peer];
					if (s.salt == salt) {
						s.last_heard = p_now;
						send_accept(p_host, s, peer, p_now); // the first accept was lost
						return;
					}
					end(peer, Ending::REPLACED, std::string(), p_host);
				}
				if (version != version_) {
					send_reject(p_host, p_from, salt, Refusal::VERSION, std::string());
					return;
				}
				if (refuse_new_) {
					send_reject(p_host, p_from, salt, Refusal::REFUSED, std::string());
					return;
				}
				if (max_peers_ > 0 && (int)sessions_.size() >= max_peers_) {
					send_reject(p_host, p_from, salt, Refusal::FULL, std::string());
					return;
				}
				const std::string why = p_host.admit(p_from, info, info_len);
				if (!why.empty()) {
					send_reject(p_host, p_from, salt, Refusal::REJECTED, why);
					return;
				}
				const int32_t id = new_id();
				Session &s = sessions_[id];
				s.addr = p_from;
				s.salt = salt;
				s.last_heard = p_now;
				by_addr_[p_from] = id;
				send_accept(p_host, s, id, p_now);
				p_host.connected(id, p_from);
			} break;
			case CTL_DISCONNECT: {
				const uint32_t salt = r.get_u32();
				const std::string text = get_text(r);
				if (peer != 0 && !r.failed() && sessions_[peer].salt == salt) {
					end(peer, Ending::CLOSED, text, p_host);
				}
			} break;
			case CTL_KEEPALIVE:
				if (peer != 0) {
					sessions_[peer].last_heard = p_now;
				}
				break;
			default:
				break;
		}
	}

	// Timeouts, and a keepalive to every peer nothing else has gone to lately.
	template <class Host>
	void update(Host &p_host, uint32_t p_now) {
		std::vector<int32_t> silent;
		for (auto &kv : sessions_) {
			Session &s = kv.second;
			if (p_now - s.last_heard > timeout_ms_) {
				silent.push_back(kv.first);
			} else if (p_now - s.last_sent >= KEEPALIVE_MS) {
				const uint8_t ka[2] = { CONTROL_BYTE, CTL_KEEPALIVE };
				p_host.send(s.addr, ka, sizeof(ka));
				s.last_sent = p_now;
			}
		}
		for (int32_t peer : silent) {
			end(peer, Ending::TIMED_OUT, std::string(), p_host);
		}
	}

	// One data packet to a connected peer. False if it isn't one.
	template <class Host>
	bool send(int32_t p_peer, const uint8_t *p_data, size_t p_size, Host &p_host, uint32_t p_now) {
		auto it = sessions_.find(p_peer);
		if (it == sessions_.end()) {
			return false;
		}
		it->second.last_sent = p_now;
		p_host.send(it->second.addr, p_data, p_size);
		return true;
	}

	// Ends a session from this side: the peer is told, with p_text as the reason, and the host hears
	// disconnected(peer, CLOSED, p_text) as it would for a peer that left.
	template <class Host>
	void disconnect(int32_t p_peer, const std::string &p_text, Host &p_host) {
		auto it = sessions_.find(p_peer);
		if (it == sessions_.end()) {
			return;
		}
		Writer w;
		w.put_u8(CONTROL_BYTE);
		w.put_u8(CTL_DISCONNECT);
		w.put_u32(it->second.salt);
		put_text(w, p_text);
		for (int i = 0; i < DISCONNECT_COPIES; i++) {
			p_host.send(it->second.addr, w.data(), w.size());
		}
		end(p_peer, Ending::CLOSED, p_text, p_host);
	}

	// Every session, ended from this side.
	template <class Host>
	void close(const std::string &p_text, Host &p_host) {
		for (int32_t peer : peers()) {
			disconnect(peer, p_text, p_host);
		}
	}

	uint32_t challenge(const Addr &p_addr, uint32_t p_window) const {
		return (uint32_t)mix64(secret_ ^ mix64((uint64_t)AddrHash()(p_addr)) ^ mix64(p_window));
	}

private:
	std::unordered_map<int32_t, Session> sessions_;
	std::unordered_map<Addr, int32_t, AddrHash> by_addr_;
	uint64_t secret_ = 0;
	std::mt19937 rng_;
	int max_peers_ = 32;
	bool refuse_new_ = false;
	uint32_t timeout_ms_ = SESSION_TIMEOUT_MS;
	uint8_t version_ = WIRE_VERSION;

	// Random, like Godot's ENet peer ids, so a peer that leaves and one that joins soon after don't
	// share an id. 1 is the server's.
	int32_t new_id() {
		std::uniform_int_distribution<int32_t> d(2, INT32_MAX);
		int32_t id;
		do {
			id = d(rng_);
		} while (sessions_.count(id));
		return id;
	}

	template <class Host>
	void send_accept(Host &p_host, Session &p_s, int32_t p_id, uint32_t p_now) {
		Writer w;
		w.put_u8(CONTROL_BYTE);
		w.put_u8(CTL_ACCEPT);
		w.put_u32(p_s.salt);
		w.put_u32((uint32_t)p_id);
		p_s.last_sent = p_now;
		p_host.send(p_s.addr, w.data(), w.size());
	}

	template <class Host>
	void send_reject(Host &p_host, const Addr &p_to, uint32_t p_salt, Refusal p_why, const std::string &p_text) {
		Writer w;
		w.put_u8(CONTROL_BYTE);
		w.put_u8(CTL_REJECT);
		w.put_u32(p_salt);
		w.put_u8((uint8_t)p_why);
		w.put_u8(version_);
		put_text(w, p_text);
		p_host.send(p_to, w.data(), w.size());
	}

	template <class Host>
	void end(int32_t p_peer, Ending p_how, const std::string &p_text, Host &p_host) {
		auto it = sessions_.find(p_peer);
		if (it == sessions_.end()) {
			return;
		}
		by_addr_.erase(it->second.addr);
		sessions_.erase(it);
		p_host.disconnected(p_peer, p_how, p_text);
	}
};

// The client side, for one server. The host sends to that server only, and passes in only what
// arrives from it. A Host provides:
//
//   void send(const uint8_t *data, size_t size)
//   void connected(int32_t peer_id)
//   void failed(Refusal why, uint8_t server_version, const std::string &text)
//   void data(const uint8_t *data, size_t size)
//   void disconnected(Ending how, const std::string &text)
class Connector {
public:
	enum State : uint8_t {
		IDLE,
		CHALLENGING,
		CONNECTING,
		CONNECTED,
		FAILED, // never connected; see the host's failed()
		ENDED,  // was connected; see the host's disconnected()
	};

	void set_timeout_ms(uint32_t p_ms) { timeout_ms_ = p_ms; }
	uint32_t timeout_ms() const { return timeout_ms_; }
	void set_version(uint8_t p_version) { version_ = p_version; }
	// Sent with the connect, for the server's host to admit or turn down.
	void set_info(const std::vector<uint8_t> &p_info) { info_ = p_info; }

	State state() const { return state_; }
	int32_t peer_id() const { return state_ == CONNECTED ? peer_id_ : 0; }
	uint32_t salt() const { return salt_; }

	// p_salt: random, new for each attempt; 0 picks one.
	template <class Host>
	void start(Host &p_host, uint32_t p_now, uint32_t p_salt = 0) {
		if (p_salt == 0) {
			std::random_device rd;
			do {
				p_salt = rd();
			} while (p_salt == 0);
		}
		salt_ = p_salt;
		state_ = CHALLENGING;
		peer_id_ = 0;
		started_ = p_now;
		send_handshake(p_host, p_now);
	}

	template <class Host>
	void receive(const uint8_t *p_data, size_t p_size, Host &p_host, uint32_t p_now) {
		if (p_size == 0) {
			return;
		}
		if (!is_control(p_data, p_size)) {
			if (state_ == CONNECTED) {
				last_heard_ = p_now;
				p_host.data(p_data, p_size);
			}
			return;
		}
		if (p_size < 2) {
			return;
		}
		Reader r(p_data + 2, p_size - 2);
		switch (p_data[1]) {
			case CTL_CHALLENGE: {
				const uint32_t salt = r.get_u32();
				const uint32_t ch = r.get_u32();
				if (r.failed() || salt != salt_ || state_ != CHALLENGING) {
					return;
				}
				challenge_ = ch;
				state_ = CONNECTING;
				send_handshake(p_host, p_now);
			} break;
			case CTL_ACCEPT: {
				const uint32_t salt = r.get_u32();
				const uint32_t id = r.get_u32();
				if (r.failed() || salt != salt_ || state_ != CONNECTING || id < 2 || id > (uint32_t)INT32_MAX) {
					return;
				}
				peer_id_ = (int32_t)id;
				state_ = CONNECTED;
				last_heard_ = p_now;
				last_sent_ = p_now;
				p_host.connected(peer_id_);
			} break;
			case CTL_REJECT: {
				const uint32_t salt = r.get_u32();
				const uint8_t why = r.get_u8();
				const uint8_t server_version = r.get_u8();
				const std::string text = get_text(r);
				if (r.failed() || salt != salt_ || (state_ != CHALLENGING && state_ != CONNECTING)) {
					return;
				}
				state_ = FAILED;
				p_host.failed(why <= (uint8_t)Refusal::REJECTED ? (Refusal)why : Refusal::REJECTED, server_version, text);
			} break;
			case CTL_DISCONNECT: {
				const uint32_t salt = r.get_u32();
				const std::string text = get_text(r);
				if (r.failed() || salt != salt_ || state_ != CONNECTED) {
					return;
				}
				state_ = ENDED;
				p_host.disconnected(Ending::CLOSED, text);
			} break;
			case CTL_KEEPALIVE:
				if (state_ == CONNECTED) {
					last_heard_ = p_now;
				}
				break;
			default:
				break;
		}
	}

	// Handshake retries and its timeout; once connected, the keepalive and the session timeout.
	template <class Host>
	void update(Host &p_host, uint32_t p_now) {
		if (state_ == CHALLENGING || state_ == CONNECTING) {
			if (p_now - started_ >= CONNECT_TIMEOUT_MS) {
				state_ = FAILED;
				p_host.failed(Refusal::NO_ANSWER, 0, std::string());
			} else if (p_now - last_sent_ >= CONNECT_RETRY_MS) {
				send_handshake(p_host, p_now);
			}
		} else if (state_ == CONNECTED) {
			if (p_now - last_heard_ > timeout_ms_) {
				state_ = ENDED;
				p_host.disconnected(Ending::TIMED_OUT, std::string());
			} else if (p_now - last_sent_ >= KEEPALIVE_MS) {
				const uint8_t ka[2] = { CONTROL_BYTE, CTL_KEEPALIVE };
				last_sent_ = p_now;
				p_host.send(ka, sizeof(ka));
			}
		}
	}

	template <class Host>
	bool send(const uint8_t *p_data, size_t p_size, Host &p_host, uint32_t p_now) {
		if (state_ != CONNECTED) {
			return false;
		}
		last_sent_ = p_now;
		p_host.send(p_data, p_size);
		return true;
	}

	// Leaves: the server is told, unless the session never got that far. No callback.
	template <class Host>
	void disconnect(Host &p_host) {
		if (state_ == CONNECTED || state_ == CONNECTING) {
			Writer w;
			w.put_u8(CONTROL_BYTE);
			w.put_u8(CTL_DISCONNECT);
			w.put_u32(salt_);
			put_text(w, std::string());
			for (int i = 0; i < DISCONNECT_COPIES; i++) {
				p_host.send(w.data(), w.size());
			}
		}
		state_ = IDLE;
		peer_id_ = 0;
	}

private:
	State state_ = IDLE;
	uint32_t salt_ = 0;
	uint32_t challenge_ = 0;
	int32_t peer_id_ = 0;
	uint32_t started_ = 0;
	uint32_t last_sent_ = 0;
	uint32_t last_heard_ = 0;
	uint32_t timeout_ms_ = SESSION_TIMEOUT_MS;
	uint8_t version_ = WIRE_VERSION;
	std::vector<uint8_t> info_;

	template <class Host>
	void send_handshake(Host &p_host, uint32_t p_now) {
		Writer w;
		w.put_u8(CONTROL_BYTE);
		if (state_ == CHALLENGING) {
			w.put_u8(CTL_CHALLENGE_REQUEST);
			w.put_u32(salt_);
			w.put_u32(0);
		} else {
			w.put_u8(CTL_CONNECT);
			w.put_u32(salt_);
			w.put_u32(challenge_);
			w.put_u8(version_);
			put_uvarint(&w, (uint32_t)info_.size());
			w.put_data(info_.data(), info_.size());
		}
		last_sent_ = p_now;
		p_host.send(w.data(), w.size());
	}
};

} // namespace goldnet
