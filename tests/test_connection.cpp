// Unit tests for the connectionless handshake and session layer (goldnet/connection.h).

#include <cstdio>
#include <deque>
#include <memory>
#include <string>
#include <vector>

#include "test_support.h"
#include "goldnet/connection.h"

using namespace goldnet;

typedef std::vector<uint8_t> Bytes;

struct Datagram {
	std::string from;
	std::string to;
	Bytes data;
};

// Everything sent, in order, until the test delivers or drops it.
struct Wire {
	std::deque<Datagram> queue;
	void put(const std::string &p_from, const std::string &p_to, const uint8_t *p_data, size_t p_size) {
		queue.push_back(Datagram{ p_from, p_to, Bytes(p_data, p_data + p_size) });
	}
};

struct ServerHost {
	Wire *wire;
	std::string addr = "server";
	std::string refuse_text;
	std::vector<int32_t> joined;
	std::vector<std::pair<int32_t, Bytes>> got;
	std::vector<std::pair<int32_t, Ending>> ended;
	std::vector<std::string> ended_text;
	std::vector<std::string> admitted_info;

	void send(const std::string &p_to, const uint8_t *p_data, size_t p_size) { wire->put(addr, p_to, p_data, p_size); }
	std::string admit(const std::string &, const uint8_t *p_info, size_t p_size) {
		admitted_info.push_back(std::string((const char *)p_info, p_size));
		return refuse_text;
	}
	void connected(int32_t p_peer, const std::string &) { joined.push_back(p_peer); }
	void data(int32_t p_peer, const uint8_t *p_data, size_t p_size) { got.push_back({ p_peer, Bytes(p_data, p_data + p_size) }); }
	void disconnected(int32_t p_peer, Ending p_how, const std::string &p_text) {
		ended.push_back({ p_peer, p_how });
		ended_text.push_back(p_text);
	}
};

struct ClientHost {
	Wire *wire;
	std::string addr;
	int32_t connected_id = 0;
	int connects = 0;
	bool refused = false;
	Refusal why = Refusal::NO_ANSWER;
	uint8_t server_version = 0;
	std::string text;
	std::vector<Bytes> got;
	bool ended = false;
	Ending how = Ending::TIMED_OUT;

	void send(const uint8_t *p_data, size_t p_size) { wire->put(addr, "server", p_data, p_size); }
	void connected(int32_t p_id) {
		connected_id = p_id;
		connects++;
	}
	void failed(Refusal p_why, uint8_t p_version, const std::string &p_text) {
		refused = true;
		why = p_why;
		server_version = p_version;
		text = p_text;
	}
	void data(const uint8_t *p_data, size_t p_size) { got.push_back(Bytes(p_data, p_data + p_size)); }
	void disconnected(Ending p_how, const std::string &p_text) {
		ended = true;
		how = p_how;
		text = p_text;
	}
};

struct Client {
	Connector conn;
	ClientHost host;
};

struct Net {
	Wire wire;
	Listener<std::string> listener{ 12345 };
	ServerHost sh{ &wire };
	std::vector<Client *> clients;
	std::vector<std::unique_ptr<Client>> owned;
	uint32_t now = 1000;

	Client *client_at(const std::string &p_addr) {
		for (Client *c : clients) {
			if (c->host.addr == p_addr) {
				return c;
			}
		}
		return nullptr;
	}

	// Delivers everything queued, and whatever that sends in turn.
	void flush() {
		while (!wire.queue.empty()) {
			Datagram d = wire.queue.front();
			wire.queue.pop_front();
			if (d.to == "server") {
				listener.receive(d.from, d.data.data(), d.data.size(), sh, now);
			} else if (Client *c = client_at(d.to)) {
				c->conn.receive(d.data.data(), d.data.size(), c->host, now);
			}
		}
	}

	void drop_all() { wire.queue.clear(); }

	void advance(uint32_t p_ms, uint32_t p_step = 50) {
		for (uint32_t t = 0; t < p_ms; t += p_step) {
			now += p_step;
			listener.update(sh, now);
			for (Client *c : clients) {
				c->conn.update(c->host, now);
			}
			flush();
		}
	}
};

static Client *add_client(Net &p_net, const std::string &p_addr) {
	p_net.owned.push_back(std::make_unique<Client>());
	Client *c = p_net.owned.back().get();
	c->host.wire = &p_net.wire;
	c->host.addr = p_addr;
	p_net.clients.push_back(c);
	return c;
}

static Client *connect(Net &p_net, const std::string &p_addr, uint32_t p_salt = 0) {
	Client *c = add_client(p_net, p_addr);
	c->conn.start(c->host, p_net.now, p_salt);
	p_net.flush();
	return c;
}

static void test_handshake() {
	Net net;
	Client *c = connect(net, "a");
	CHECK(c->conn.state() == Connector::CONNECTED);
	CHECK(c->host.connects == 1);
	CHECK(c->host.connected_id >= 2);
	CHECK(net.sh.joined.size() == 1 && net.sh.joined[0] == c->host.connected_id);
	CHECK(net.listener.has(c->host.connected_id));

	const uint8_t up[] = { WIRE_VERSION, 1, 2, 3 };
	CHECK(c->conn.send(up, sizeof(up), c->host, net.now));
	const uint8_t down[] = { WIRE_VERSION, 9 };
	CHECK(net.listener.send(c->host.connected_id, down, sizeof(down), net.sh, net.now));
	net.flush();
	CHECK(net.sh.got.size() == 1 && net.sh.got[0].first == c->host.connected_id);
	CHECK(net.sh.got[0].second == Bytes(up, up + sizeof(up)));
	CHECK(c->host.got.size() == 1 && c->host.got[0] == Bytes(down, down + sizeof(down)));
	printf("  handshake and data both ways: ok\n");
}

static void test_info_reaches_admit() {
	Net net;
	Client *c = add_client(net, "a");
	c->conn.set_info(Bytes{ 'h', 'i' });
	c->conn.start(c->host, net.now);
	net.flush();
	CHECK(net.sh.admitted_info.size() == 1 && net.sh.admitted_info[0] == "hi");
	printf("  connect info reaches admit: ok\n");
}

static void test_no_amplification() {
	Net net;
	Client *c = add_client(net, "a");
	c->conn.start(c->host, net.now);
	CHECK(net.wire.queue.size() == 1);
	const size_t ask = net.wire.queue.front().data.size();
	Wire w;
	ServerHost probe{ &w };
	const uint8_t req[] = { CONTROL_BYTE, CTL_CHALLENGE_REQUEST, 1, 2, 3, 4, 0, 0, 0, 0 };
	net.listener.receive("x", req, sizeof(req), probe, net.now);
	CHECK(w.queue.size() == 1);
	CHECK(w.queue.front().data.size() <= ask);
	CHECK(w.queue.front().data.size() <= sizeof(req));
	printf("  a challenge is no bigger than its request: ok\n");
}

static void test_bad_challenge_ignored() {
	Net net;
	Wire &w = net.wire;
	const uint8_t connect[] = { CONTROL_BYTE, CTL_CONNECT, 1, 0, 0, 0, 0xDE, 0xAD, 0xBE, 0xEF, WIRE_VERSION, 0 };
	net.listener.receive("a", connect, sizeof(connect), net.sh, net.now);
	CHECK(w.queue.empty());
	CHECK(net.sh.joined.empty());

	// A challenge earned at one address doesn't open a session at another.
	const uint32_t ch = net.listener.challenge("a", net.now / CHALLENGE_WINDOW_MS);
	Writer cw;
	cw.put_u8(CONTROL_BYTE);
	cw.put_u8(CTL_CONNECT);
	cw.put_u32(7);
	cw.put_u32(ch);
	cw.put_u8(WIRE_VERSION);
	put_uvarint(&cw, 0);
	net.listener.receive("b", cw.data(), cw.size(), net.sh, net.now);
	CHECK(w.queue.empty());
	CHECK(net.sh.joined.empty());
	net.listener.receive("a", cw.data(), cw.size(), net.sh, net.now);
	CHECK(net.sh.joined.size() == 1);
	printf("  a connect without its address's challenge gets no answer: ok\n");
}

static void test_challenge_expires() {
	Net net;
	const uint32_t ch = net.listener.challenge("a", net.now / CHALLENGE_WINDOW_MS);
	Writer cw;
	cw.put_u8(CONTROL_BYTE);
	cw.put_u8(CTL_CONNECT);
	cw.put_u32(7);
	cw.put_u32(ch);
	cw.put_u8(WIRE_VERSION);
	put_uvarint(&cw, 0);
	net.listener.receive("a", cw.data(), cw.size(), net.sh, net.now + CHALLENGE_WINDOW_MS);
	CHECK(net.sh.joined.size() == 1); // the next window still takes it
	Net late;
	late.listener.receive("a", cw.data(), cw.size(), late.sh, late.now + 2 * CHALLENGE_WINDOW_MS);
	CHECK(late.sh.joined.empty());
	printf("  a challenge lasts its window and the next: ok\n");
}

static void test_version_mismatch() {
	Net net;
	Client *c = add_client(net, "a");
	c->conn.set_version(WIRE_VERSION + 1);
	c->conn.start(c->host, net.now);
	net.flush();
	CHECK(c->conn.state() == Connector::FAILED);
	CHECK(c->host.refused && c->host.why == Refusal::VERSION);
	CHECK(c->host.server_version == WIRE_VERSION);
	CHECK(net.sh.joined.empty());
	printf("  a different version is refused, with the server's: ok\n");
}

static void test_full_refused_rejected() {
	Net net;
	net.listener.set_max_peers(1);
	connect(net, "a");
	Client *b = connect(net, "b");
	CHECK(b->host.refused && b->host.why == Refusal::FULL);

	Net net2;
	net2.listener.set_refuse_new(true);
	Client *c = connect(net2, "c");
	CHECK(c->host.refused && c->host.why == Refusal::REFUSED);

	Net net3;
	net3.sh.refuse_text = "banned";
	Client *d = connect(net3, "d");
	CHECK(d->host.refused && d->host.why == Refusal::REJECTED && d->host.text == "banned");
	CHECK(net3.sh.joined.empty());
	printf("  full, refusing and turned down by the host: ok\n");
}

static void test_lost_accept() {
	Net net;
	Client *c = add_client(net, "a");
	c->conn.start(c->host, net.now);
	net.flush(); // request -> challenge -> connect -> accept: all delivered
	CHECK(c->conn.state() == Connector::CONNECTED);

	Net lossy;
	Client *d = add_client(lossy, "a");
	d->conn.start(d->host, lossy.now);
	// Deliver until the accept, then drop it.
	while (!lossy.wire.queue.empty()) {
		Datagram dg = lossy.wire.queue.front();
		lossy.wire.queue.pop_front();
		if (dg.to == "server") {
			lossy.listener.receive(dg.from, dg.data.data(), dg.data.size(), lossy.sh, lossy.now);
		} else if (dg.data.size() > 1 && dg.data[1] == CTL_ACCEPT) {
			continue;
		} else {
			d->conn.receive(dg.data.data(), dg.data.size(), d->host, lossy.now);
		}
	}
	CHECK(d->conn.state() == Connector::CONNECTING);
	CHECK(lossy.sh.joined.size() == 1);
	const int32_t id = lossy.sh.joined[0];
	lossy.advance(CONNECT_RETRY_MS + 100);
	CHECK(d->conn.state() == Connector::CONNECTED);
	CHECK(d->host.connected_id == id); // the same session, accepted again
	CHECK(lossy.sh.joined.size() == 1);
	printf("  a lost accept is answered again, same peer: ok\n");
}

static void test_reconnect_replaces() {
	Net net;
	Client *c = connect(net, "a", 111);
	const int32_t first = c->host.connected_id;
	Client *again = add_client(net, "a2");
	again->host.addr = "a"; // the same address, a new process
	net.clients.erase(net.clients.begin()); // the old one is gone
	again->conn.start(again->host, net.now, 222);
	net.flush();
	CHECK(again->conn.state() == Connector::CONNECTED);
	CHECK(again->host.connected_id != first);
	CHECK(net.sh.ended.size() == 1 && net.sh.ended[0].first == first && net.sh.ended[0].second == Ending::REPLACED);
	CHECK(!net.listener.has(first) && net.listener.has(again->host.connected_id));
	printf("  a new salt from a known address replaces the session: ok\n");
}

static void test_timeouts() {
	Net net;
	Client *c = connect(net, "a");
	const int32_t id = c->host.connected_id;
	net.clients.clear(); // the client goes silent
	net.advance(SESSION_TIMEOUT_MS + 500);
	CHECK(!net.listener.has(id));
	CHECK(net.sh.ended.size() == 1 && net.sh.ended[0].second == Ending::TIMED_OUT);

	Net net2;
	Client *d = connect(net2, "b");
	// The server goes silent: its packets are dropped from here on.
	for (uint32_t t = 0; t < SESSION_TIMEOUT_MS + 500; t += 50) {
		net2.now += 50;
		d->conn.update(d->host, net2.now);
		net2.drop_all();
	}
	CHECK(d->host.ended && d->host.how == Ending::TIMED_OUT);
	CHECK(d->conn.state() == Connector::ENDED);
	printf("  silence ends a session at both ends: ok\n");
}

static void test_keepalive() {
	Net net;
	Client *c = connect(net, "a");
	net.advance(10 * KEEPALIVE_MS);
	CHECK(c->conn.state() == Connector::CONNECTED);
	CHECK(net.listener.has(c->host.connected_id));

	// Steady data in both directions means no keepalives at all.
	Net busy;
	Client *d = connect(busy, "b");
	int keepalives = 0;
	const uint8_t pkt[] = { WIRE_VERSION, 0 };
	for (int i = 0; i < 100; i++) {
		busy.now += 50;
		d->conn.send(pkt, sizeof(pkt), d->host, busy.now);
		busy.listener.send(d->host.connected_id, pkt, sizeof(pkt), busy.sh, busy.now);
		busy.listener.update(busy.sh, busy.now);
		d->conn.update(d->host, busy.now);
		for (const Datagram &dg : busy.wire.queue) {
			if (dg.data.size() == 2 && dg.data[0] == CONTROL_BYTE && dg.data[1] == CTL_KEEPALIVE) {
				keepalives++;
			}
		}
		busy.flush();
	}
	CHECK(keepalives == 0);
	printf("  keepalives only when nothing else goes: ok\n");
}

static void test_disconnect() {
	Net net;
	Client *c = connect(net, "a");
	const int32_t id = c->host.connected_id;
	net.listener.disconnect(id, "kicked", net.sh);
	net.flush();
	CHECK(c->host.ended && c->host.how == Ending::CLOSED && c->host.text == "kicked");
	CHECK(!net.listener.has(id));
	CHECK(net.sh.ended.size() == 1 && net.sh.ended_text[0] == "kicked");

	Net net2;
	Client *d = connect(net2, "b");
	d->conn.disconnect(d->host);
	net2.flush();
	CHECK(net2.sh.ended.size() == 1 && net2.sh.ended[0].second == Ending::CLOSED);
	CHECK(d->conn.state() == Connector::IDLE);
	CHECK(!d->host.ended); // leaving is no news to the one who left
	printf("  disconnect from either end, with a reason: ok\n");
}

static void test_spoofed_disconnect_ignored() {
	Net net;
	Client *c = connect(net, "a", 5);
	Writer w;
	w.put_u8(CONTROL_BYTE);
	w.put_u8(CTL_DISCONNECT);
	w.put_u32(6); // not the session's salt
	put_text(w, "");
	net.listener.receive("a", w.data(), w.size(), net.sh, net.now);
	c->conn.receive(w.data(), w.size(), c->host, net.now);
	CHECK(net.listener.has(c->host.connected_id));
	CHECK(c->conn.state() == Connector::CONNECTED);
	printf("  a disconnect without the salt is ignored: ok\n");
}

static void test_strangers_and_early_data() {
	Net net;
	const uint8_t pkt[] = { WIRE_VERSION, 1 };
	net.listener.receive("nobody", pkt, sizeof(pkt), net.sh, net.now);
	CHECK(net.sh.got.empty());
	CHECK(net.wire.queue.empty());

	Client *c = add_client(net, "a");
	c->conn.start(c->host, net.now);
	c->conn.receive(pkt, sizeof(pkt), c->host, net.now);
	CHECK(c->host.got.empty());
	printf("  data from a stranger, or before connecting, is dropped: ok\n");
}

static void test_no_answer() {
	Net net;
	Client *c = add_client(net, "a");
	c->conn.start(c->host, net.now);
	int asks = 0;
	for (uint32_t t = 0; t < CONNECT_TIMEOUT_MS + 100; t += 50) {
		net.now += 50;
		c->conn.update(c->host, net.now);
		asks += (int)net.wire.queue.size();
		net.drop_all();
	}
	CHECK(c->host.refused && c->host.why == Refusal::NO_ANSWER);
	CHECK(asks >= (int)(CONNECT_TIMEOUT_MS / CONNECT_RETRY_MS) - 2);
	printf("  no answer fails after the timeout, asking all along: ok\n");
}

static void test_stale_salt_ignored() {
	Net net;
	Client *c = add_client(net, "a");
	c->conn.start(c->host, net.now, 1);
	Bytes old_ask = net.wire.queue.front().data;
	net.drop_all();
	c->conn.start(c->host, net.now, 2); // abandoned the first attempt
	net.drop_all();
	net.listener.receive("a", old_ask.data(), old_ask.size(), net.sh, net.now);
	net.flush(); // the challenge for salt 1 arrives
	CHECK(c->conn.state() == Connector::CHALLENGING);
	printf("  an answer to an abandoned attempt is ignored: ok\n");
}

static void test_truncated_control() {
	Net net;
	Client *c = connect(net, "a");
	Wire w;
	ServerHost sh{ &w };
	Listener<std::string> l(99);
	std::vector<Bytes> samples;
	{
		Writer cw;
		cw.put_u8(CONTROL_BYTE);
		cw.put_u8(CTL_CONNECT);
		cw.put_u32(1);
		cw.put_u32(2);
		cw.put_u8(WIRE_VERSION);
		put_uvarint(&cw, 4);
		cw.put_u32(0);
		samples.push_back(Bytes(cw.data(), cw.data() + cw.size()));
	}
	for (uint8_t type = 0; type < 10; type++) {
		samples.push_back(Bytes{ CONTROL_BYTE, type, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12 });
	}
	for (const Bytes &s : samples) {
		for (size_t n = 0; n <= s.size(); n++) {
			l.receive("z", s.data(), n, sh, net.now);
			c->conn.receive(s.data(), n, c->host, net.now);
		}
	}
	CHECK(c->conn.state() == Connector::CONNECTED);
	CHECK(sh.joined.empty());
	printf("  truncated and unknown control packets are ignored: ok\n");
}

static void test_ids_distinct() {
	Net net;
	net.listener.set_max_peers(64);
	std::vector<int32_t> ids;
	for (int i = 0; i < 40; i++) {
		Client *c = connect(net, "c" + std::to_string(i));
		CHECK(c->conn.state() == Connector::CONNECTED);
		const int32_t id = c->host.connected_id;
		CHECK(id >= 2);
		for (int32_t other : ids) {
			CHECK(other != id);
		}
		ids.push_back(id);
	}
	printf("  peer ids are distinct and never 0 or 1: ok\n");
}

int main() {
	printf("connection:\n");
	test_handshake();
	test_info_reaches_admit();
	test_no_amplification();
	test_bad_challenge_ignored();
	test_challenge_expires();
	test_version_mismatch();
	test_full_refused_rejected();
	test_lost_accept();
	test_reconnect_replaces();
	test_timeouts();
	test_keepalive();
	test_disconnect();
	test_spoofed_disconnect_ignored();
	test_strangers_and_early_data();
	test_no_answer();
	test_stale_salt_ignored();
	test_truncated_control();
	test_ids_distinct();
	printf("connection: %d checks passed\n", checks);
	return 0;
}
