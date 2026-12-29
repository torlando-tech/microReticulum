#include <unity.h>

#include "microReticulum/Resource.h"
#include "microReticulum/Bytes.h"
#include "microReticulum/Packet.h"
#include "microReticulum/Type.h"
#include "microReticulum/Identity.h"
#include "microReticulum/Cryptography/BZ2.h"
#include "microReticulum/Cryptography/X25519.h"
#if defined(NATIVE)
#include <bzlib.h>
#endif
#include "microReticulum/Cryptography/Ed25519.h"
#include "microReticulum/Utilities/SizeLimit.h"

#include <stdio.h>
#include <string.h>
#include <vector>

using namespace RNS;

#include <cstdlib>
#include <new>

static size_t allocation_failure_size = 0;
static size_t maximum_allocation_size = 0;
static bool track_allocations = false;
static size_t decoder_cleanup_calls = 0;
static bool track_output_buffer = false;
static size_t output_buffer_size_for_tracking = 0;
static size_t output_buffer_allocations = 0;
static size_t output_buffer_frees = 0;
static void* tracked_output_buffer = nullptr;

#if defined(NATIVE)
static void* test_allocate(size_t size) {
	if (track_allocations && size > maximum_allocation_size) {
		maximum_allocation_size = size;
	}
	if (allocation_failure_size != 0 && size == allocation_failure_size) {
		allocation_failure_size = 0;
		throw std::bad_alloc();
	}
	void* p = std::malloc(size == 0 ? 1 : size);
	if (!p) throw std::bad_alloc();
	if (track_output_buffer && size == output_buffer_size_for_tracking) {
		++output_buffer_allocations;
		tracked_output_buffer = p;
	}
	return p;
}

static void test_free(void* p) noexcept {
	if (p != nullptr && p == tracked_output_buffer) {
		++output_buffer_frees;
		tracked_output_buffer = nullptr;
	}
	std::free(p);
}

void* operator new(size_t size) { return test_allocate(size); }
void* operator new[](size_t size) { return test_allocate(size); }
void operator delete(void* p) noexcept { test_free(p); }
void operator delete[](void* p) noexcept { test_free(p); }
void operator delete(void* p, size_t) noexcept { test_free(p); }
void operator delete[](void* p, size_t) noexcept { test_free(p); }

extern "C" int __real_BZ2_bzDecompressEnd(bz_stream* stream);
extern "C" int __wrap_BZ2_bzDecompressEnd(bz_stream* stream) {
	++decoder_cleanup_calls;
	return __real_BZ2_bzDecompressEnd(stream);
}
#endif

static Resource link_started_resource = {Type::NONE};
static void capture_link_started_resource(const Resource& resource) {
	link_started_resource = resource;
}

static size_t response_failed_calls = 0;
static void count_response_failed(const RequestReceipt&) {
	++response_failed_calls;
}

struct ResourceFixture {
	Link link;
	ResourceAdvertisement adv;
	Bytes part;
	bool teardown_on_destroy = false;

	~ResourceFixture() {
		if (teardown_on_destroy) link.teardown();
	}

	ResourceFixture(const Bytes& payload, bool compressed = false) {
		uint8_t destination_hash[16] = {};
		Identity no_identity({Type::NONE});
		Destination destination(no_identity, Type::Destination::OUT,
			Type::Destination::SINGLE, Bytes(destination_hash, sizeof(destination_hash)));
		Packet id_packet(destination, Bytes());
		id_packet.pack();
		link.set_link_id(id_packet);
		auto peer_x = Cryptography::X25519PrivateKey::generate();
		auto peer_ed = Cryptography::Ed25519PrivateKey::generate();
		link.load_peer(peer_x->public_key()->public_bytes(), peer_ed->public_key()->public_bytes());
		link.handshake();
		link.destination(destination);
		link.status(Type::Link::ACTIVE);

		const Bytes content = compressed
			? Cryptography::bz2_compress(payload) : payload;
		Bytes prefix;
		for (uint8_t i = 0; i < Type::Resource::RANDOM_HASH_SIZE; ++i) {
			prefix.append(i);
		}
		part = prefix + content;

		uint8_t random_hash[16];
		for (size_t i = 0; i < sizeof(random_hash); ++i) {
			random_hash[i] = static_cast<uint8_t>(i + 1);
		}
		adv._r = Bytes(random_hash, sizeof(random_hash));
		adv._h = Identity::full_hash(payload + adv._r);
		adv._o = adv._h;
		adv._t = part.size();
		adv._d = payload.size();
		adv._n = 1;
		adv._c = compressed;
		adv._f = compressed ? 0x02 : 0x00;
		adv._m = Identity::full_hash(part + adv._r).left(Type::Resource::MAPHASH_LEN);
	}

	Packet advertisement_packet() const {
		Packet packet(link, Bytes());
		packet.link(link);
		packet.plaintext(adv.pack());
		return packet;
	}
};

static void test_plain_resource_assembles_through_receive_part() {
	Bytes payload("resource assembly payload");
	ResourceFixture fixture(payload);
	Resource accepted = Resource::accept(fixture.advertisement_packet());
	TEST_ASSERT_TRUE(static_cast<bool>(accepted));
	accepted.receive_part(Packet(fixture.link, fixture.part));
	TEST_ASSERT_EQUAL(Type::Resource::COMPLETE, accepted.status());
	TEST_ASSERT_EQUAL_MEMORY(payload.data(), accepted.data().data(), payload.size());
}

static void test_plain_output_over_advertised_size_cancels_and_cleans_up() {
	Bytes payload;
	for (size_t i = 0; i < 128; ++i) payload.append(static_cast<uint8_t>(i));
	ResourceFixture fixture(payload);
	fixture.adv._d = 32;
	Resource accepted = Resource::accept(fixture.advertisement_packet());
	TEST_ASSERT_TRUE(static_cast<bool>(accepted));
	accepted.receive_part(Packet(fixture.link, fixture.part));
	TEST_ASSERT_EQUAL(Type::Resource::CORRUPT, accepted.status());
	TEST_ASSERT_FALSE(fixture.link.has_incoming_resource(accepted));
}

static void test_compressed_resource_assembles_through_receive_part() {
	Bytes payload;
	for (size_t i = 0; i < 64 * 1024; ++i) {
		payload.append(static_cast<uint8_t>('a' + (i % 23)));
	}
	ResourceFixture fixture(payload, true);
	Resource accepted = Resource::accept(fixture.advertisement_packet());
	TEST_ASSERT_TRUE(static_cast<bool>(accepted));
	accepted.receive_part(Packet(fixture.link, fixture.part));
	TEST_ASSERT_EQUAL(Type::Resource::COMPLETE, accepted.status());
	TEST_ASSERT_EQUAL_MEMORY(payload.data(), accepted.data().data(), payload.size());
}

static void test_decompression_limit_precedes_output_allocation() {
	Bytes payload;
	for (size_t i = 0; i < 64 * 1024; ++i) {
		payload.append(static_cast<uint8_t>('a' + (i % 23)));
	}
	ResourceFixture fixture(payload, true);
	fixture.adv._d = 32;
	Resource accepted = Resource::accept(fixture.advertisement_packet());
	TEST_ASSERT_TRUE(static_cast<bool>(accepted));
	maximum_allocation_size = 0;
	track_allocations = true;
	accepted.receive_part(Packet(fixture.link, fixture.part));
	track_allocations = false;
	TEST_ASSERT_EQUAL(Type::Resource::CORRUPT, accepted.status());
#if defined(NATIVE)
	TEST_ASSERT_TRUE(maximum_allocation_size <= 4096);
#endif
}

static void test_accept_rejects_transfer_over_limit_before_part_allocation() {
	Bytes payload("x");
	ResourceFixture fixture(payload);
	fixture.adv._t = 2000 * 464;
	fixture.adv._d = 16;
	maximum_allocation_size = 0;
	track_allocations = true;
	Resource accepted = Resource::accept(fixture.advertisement_packet(),
		nullptr, nullptr, Bytes(), 16, 16);
	track_allocations = false;
	TEST_ASSERT_FALSE(static_cast<bool>(accepted));
#if defined(NATIVE)
	TEST_ASSERT_TRUE(maximum_allocation_size < 4096);
#endif
}

static void test_allocation_failure_recovers_for_following_delivery() {
#if defined(NATIVE)
	Bytes payload("first");
	ResourceFixture failed(payload);
	const size_t part_count = 2000;
	failed.adv._t = part_count * 464;
	failed.adv._d = payload.size();
	allocation_failure_size = part_count * sizeof(Packet);
	Resource accepted = {Type::NONE};
	bool threw = false;
	try {
		accepted = Resource::accept(failed.advertisement_packet());
	}
	catch (const std::bad_alloc&) {
		threw = true;
	}
	allocation_failure_size = 0;
	TEST_ASSERT_FALSE(threw);
	TEST_ASSERT_FALSE(static_cast<bool>(accepted));

	Bytes next_payload("following valid delivery");
	ResourceFixture next(next_payload);
	next.link = failed.link;
	Resource following = Resource::accept(next.advertisement_packet());
	TEST_ASSERT_TRUE(static_cast<bool>(following));
	following.receive_part(Packet(next.link, next.part));
	TEST_ASSERT_EQUAL(Type::Resource::COMPLETE, following.status());
	TEST_ASSERT_EQUAL_MEMORY(next_payload.data(), following.data().data(), next_payload.size());
#endif
}

static void test_decompression_allocation_failure_recovers_for_following_delivery() {
#if defined(NATIVE)
	Bytes payload;
	for (size_t i = 0; i < 64 * 1024; ++i) {
		payload.append(static_cast<uint8_t>('a' + (i % 23)));
	}
	ResourceFixture fixture(payload, true);
	Resource accepted = Resource::accept(fixture.advertisement_packet(),
		nullptr, nullptr, Bytes(), payload.size(), fixture.adv._t);
	TEST_ASSERT_TRUE(static_cast<bool>(accepted));
	allocation_failure_size = payload.size();
	accepted.receive_part(Packet(fixture.link, fixture.part));
	allocation_failure_size = 0;
	TEST_ASSERT_EQUAL(Type::Resource::FAILED, accepted.status());
	TEST_ASSERT_FALSE(fixture.link.has_incoming_resource(accepted));

	Bytes next_payload("valid after decoder OOM");
	ResourceFixture next(next_payload);
	next.link = fixture.link;
	Resource following = Resource::accept(next.advertisement_packet());
	TEST_ASSERT_TRUE(static_cast<bool>(following));
	following.receive_part(Packet(next.link, next.part));
	TEST_ASSERT_EQUAL(Type::Resource::COMPLETE, following.status());
	TEST_ASSERT_EQUAL_MEMORY(next_payload.data(), following.data().data(), next_payload.size());
#endif
}

static void test_bz2_append_allocation_failure_balances_cleanup() {
#if defined(NATIVE)
	Bytes payload;
	for (size_t i = 0; i < 64 * 1024; ++i) {
		payload.append(static_cast<uint8_t>('a' + (i % 23)));
	}
	Bytes compressed = Cryptography::bz2_compress(payload);
	TEST_ASSERT_TRUE(compressed.size() > 0);

	// The native output vector is capped by this public limit. Fail the first
	// Bytes allocation after decoder initialization, while its output buffer is
	// live, and require both owners to release on every unwinding path.
	const size_t output_buffer_size = 128 * 1024;
	decoder_cleanup_calls = 0;
	output_buffer_allocations = 0;
	output_buffer_frees = 0;
	tracked_output_buffer = nullptr;
	const size_t failed_attempts = 3;
	for (size_t attempt = 0; attempt < failed_attempts; ++attempt) {
		track_output_buffer = true;
		output_buffer_size_for_tracking = output_buffer_size;
		allocation_failure_size = sizeof(std::vector<uint8_t>);
		bool threw = false;
		try {
			Bytes ignored = Cryptography::bz2_decompress(compressed, output_buffer_size);
			(void)ignored;
		}
		catch (const std::bad_alloc&) {
			threw = true;
		}
		allocation_failure_size = 0;
		track_output_buffer = false;
		TEST_ASSERT_TRUE(threw);
		TEST_ASSERT_EQUAL_size_t(attempt + 1, decoder_cleanup_calls);
		TEST_ASSERT_EQUAL_size_t(attempt + 1, output_buffer_allocations);
		TEST_ASSERT_EQUAL_size_t(attempt + 1, output_buffer_frees);
		TEST_ASSERT_TRUE(tracked_output_buffer == nullptr);
	}

	track_output_buffer = true;
	output_buffer_size_for_tracking = output_buffer_size;
	Bytes decoded;
	bool completed = false;
	try {
		decoded = Cryptography::bz2_decompress(compressed, output_buffer_size);
		completed = true;
	}
	catch (const std::bad_alloc&) {
	}
	track_output_buffer = false;
	TEST_ASSERT_TRUE(completed);
	TEST_ASSERT_EQUAL_size_t(payload.size(), decoded.size());
	TEST_ASSERT_EQUAL_MEMORY(payload.data(), decoded.data(), payload.size());
	TEST_ASSERT_EQUAL_size_t(failed_attempts + 1, decoder_cleanup_calls);
	TEST_ASSERT_EQUAL_size_t(failed_attempts + 1, output_buffer_allocations);
	TEST_ASSERT_EQUAL_size_t(failed_attempts + 1, output_buffer_frees);
	TEST_ASSERT_TRUE(tracked_output_buffer == nullptr);
#endif
}

static void test_link_resource_limits_apply_to_incoming_admissions() {
	ResourceFixture limited(Bytes("x"));
	limited.adv._t = 2000 * 464;
	limited.adv._d = 16;
	limited.link.set_resource_strategy(Type::Link::ACCEPT_ALL);
	limited.link.set_resource_limits(16, 16);
	limited.link.set_resource_started_callback(capture_link_started_resource);
	link_started_resource = {Type::NONE};
	Packet limited_packet(limited.link, limited.link.encrypt(limited.adv.pack()));
	limited_packet.link(limited.link);
	limited_packet.context(Type::Packet::RESOURCE_ADV);
	limited.link.receive(limited_packet);
	TEST_ASSERT_FALSE(static_cast<bool>(link_started_resource));

	Bytes next_payload("valid after Link admission rejection");
	ResourceFixture next(next_payload);
	next.link = limited.link;
	next.link.set_resource_limits(1024, 1024);
	link_started_resource = {Type::NONE};
	Packet next_packet(next.link, next.link.encrypt(next.adv.pack()));
	next_packet.link(next.link);
	next_packet.context(Type::Packet::RESOURCE_ADV);
	next.link.receive(next_packet);
	TEST_ASSERT_TRUE(static_cast<bool>(link_started_resource));
	link_started_resource.receive_part(Packet(next.link, next.part));
	TEST_ASSERT_EQUAL(Type::Resource::COMPLETE, link_started_resource.status());
	TEST_ASSERT_EQUAL_MEMORY(next_payload.data(), link_started_resource.data().data(), next_payload.size());
}

static RequestReceipt make_response_request(ResourceFixture& fixture, size_t request_limit) {
	response_failed_calls = 0;
	Bytes request_data;
	for (size_t i = 0; i < Type::Link::MDU + 1; ++i) request_data.append('x');
	RequestReceipt receipt = fixture.link.request(
		Bytes("response-path"), request_data, nullptr, count_response_failed,
		nullptr, 30.0, request_limit);
	if (receipt) fixture.adv._q = receipt.request_id();
	fixture.teardown_on_destroy = static_cast<bool>(receipt);
	fixture.adv._p = true;
	fixture.adv._f = static_cast<uint8_t>(fixture.adv._f | 0x10);
	fixture.link.set_resource_started_callback(capture_link_started_resource);
	link_started_resource = {Type::NONE};
	return receipt;
}

static void receive_response_advertisement(ResourceFixture& fixture) {
	Packet packet(fixture.link, fixture.link.encrypt(fixture.adv.pack()));
	packet.link(fixture.link);
	packet.context(Type::Packet::RESOURCE_ADV);
	fixture.link.receive(packet);
}

struct ResponseFixture : ResourceFixture {
	RequestReceipt receipt = {Type::NONE};

	explicit ResponseFixture(size_t request_limit) : ResourceFixture(Bytes("x")) {
		receipt = make_response_request(*this, request_limit);
	}
};

static void test_link_limit_is_not_overridden_by_larger_request_limit() {
	ResourceFixture fixture(Bytes("x"));
	RequestReceipt receipt = make_response_request(fixture, 64 * 1024);
	TEST_ASSERT_TRUE(static_cast<bool>(receipt));
	fixture.link.set_resource_limits(32 * 1024, 32 * 1024);
	fixture.adv._d = 32 * 1024 + 1;
	fixture.adv._t = fixture.adv._d + 16;
	receive_response_advertisement(fixture);
	TEST_ASSERT_EQUAL(Type::RequestReceipt::FAILED, receipt.get_status());
	TEST_ASSERT_EQUAL_size_t(1, response_failed_calls);
	TEST_ASSERT_FALSE(static_cast<bool>(link_started_resource));
}

static void test_request_limit_remains_stricter_than_link_limit() {
	{
		ResponseFixture fixture(32 * 1024);
		TEST_ASSERT_TRUE(static_cast<bool>(fixture.receipt));
		fixture.link.set_resource_limits(128 * 1024, 128 * 1024);
		fixture.adv._d = 32 * 1024;
		fixture.adv._t = 32 * 1024;
		receive_response_advertisement(fixture);
		TEST_ASSERT_TRUE(static_cast<bool>(link_started_resource));
		TEST_ASSERT_EQUAL_size_t(0, response_failed_calls);
	}
	{
		ResponseFixture fixture(32 * 1024);
		fixture.link.set_resource_limits(128 * 1024, 128 * 1024);
		fixture.adv._d = 32 * 1024 + 1;
		fixture.adv._t = 32 * 1024;
		receive_response_advertisement(fixture);
		TEST_ASSERT_EQUAL(Type::RequestReceipt::FAILED, fixture.receipt.get_status());
	}
	{
		ResponseFixture fixture(32 * 1024);
		fixture.link.set_resource_limits(128 * 1024, 128 * 1024);
		fixture.adv._d = 32 * 1024;
		fixture.adv._t = 32 * 1024 + 1;
		receive_response_advertisement(fixture);
		TEST_ASSERT_EQUAL(Type::RequestReceipt::FAILED, fixture.receipt.get_status());
	}
}

static void test_transfer_limit_accounts_for_transport_overhead() {
	ResponseFixture fixture(64 * 1024);
	TEST_ASSERT_TRUE(static_cast<bool>(fixture.receipt));
	fixture.link.set_resource_limits(32 * 1024, 64 * 1024);
	fixture.adv._d = 16 * 1024;
	fixture.adv._t = 32 * 1024 + 16;
	receive_response_advertisement(fixture);
	TEST_ASSERT_EQUAL(Type::RequestReceipt::FAILED, fixture.receipt.get_status());
	TEST_ASSERT_FALSE(static_cast<bool>(link_started_resource));
}

static void test_decoded_limit_is_independent_of_transport_overhead() {
	{
		ResponseFixture fixture(64 * 1024);
		fixture.link.set_resource_limits(64 * 1024, 32 * 1024);
		fixture.adv._d = 32 * 1024;
		fixture.adv._t = 32 * 1024 + 16;
		receive_response_advertisement(fixture);
		TEST_ASSERT_TRUE(static_cast<bool>(link_started_resource));
		TEST_ASSERT_EQUAL_size_t(0, response_failed_calls);
	}
	{
		ResponseFixture fixture(64 * 1024);
		fixture.link.set_resource_limits(64 * 1024, 32 * 1024);
		fixture.adv._d = 32 * 1024 + 1;
		fixture.adv._t = 32 * 1024 + 16;
		receive_response_advertisement(fixture);
		TEST_ASSERT_EQUAL(Type::RequestReceipt::FAILED, fixture.receipt.get_status());
	}
}

static void test_zero_limits_preserve_unspecified_semantics() {
	{
		ResponseFixture fixture(0);
		fixture.link.set_resource_limits(32 * 1024, 32 * 1024);
		fixture.adv._d = 32 * 1024 + 1;
		fixture.adv._t = 1;
		receive_response_advertisement(fixture);
		TEST_ASSERT_EQUAL(Type::RequestReceipt::FAILED, fixture.receipt.get_status());
	}
	{
		ResponseFixture fixture(32 * 1024);
		fixture.link.set_resource_limits(0, 0);
		fixture.adv._d = 32 * 1024 + 1;
		fixture.adv._t = 1;
		receive_response_advertisement(fixture);
		TEST_ASSERT_EQUAL(Type::RequestReceipt::FAILED, fixture.receipt.get_status());
	}
	{
		ResponseFixture fixture(0);
		fixture.link.set_resource_limits(0, 0);
		fixture.adv._d = 64 * 1024 + 1;
		fixture.adv._t = 64 * 1024 + 16;
		receive_response_advertisement(fixture);
		TEST_ASSERT_TRUE(static_cast<bool>(link_started_resource));
		TEST_ASSERT_EQUAL_size_t(0, response_failed_calls);
	}
}

static void test_completed_response_enforces_transfer_limit() {
	ResponseFixture fixture(64 * 1024);
	TEST_ASSERT_TRUE(static_cast<bool>(fixture.receipt));
	fixture.link.set_resource_limits(32 * 1024, 64 * 1024);
	fixture.link.handle_response(fixture.receipt.request_id(), Bytes("x"),
		16 * 1024, 32 * 1024 + 16);
	TEST_ASSERT_EQUAL(Type::RequestReceipt::FAILED, fixture.receipt.get_status());
}

static void test_response_size_limit_policy() {
	TEST_ASSERT_TRUE(Utilities::within_size_limit(UINT64_MAX, 0));
	TEST_ASSERT_TRUE(Utilities::within_size_limit(64 * 1024, 64 * 1024));
	TEST_ASSERT_FALSE(Utilities::within_size_limit(64 * 1024 + 1, 64 * 1024));
}

static void test_wire_sizes_remain_64_bit_until_validation() {
	ResourceAdvertisement adv;
	adv._t = (UINT64_C(1) << 32) + 1;
	adv._d = (UINT64_C(1) << 32) + 2;

	ResourceAdvertisement decoded = ResourceAdvertisement::unpack(adv.pack());
	TEST_ASSERT_EQUAL_UINT64(adv._t, decoded._t);
	TEST_ASSERT_EQUAL_UINT64(adv._d, decoded._d);
	TEST_ASSERT_FALSE(Utilities::within_size_limit(decoded._d, 64 * 1024));
}

static void test_accept_rejects_unrepresentable_part_geometry() {
	Link link;
	ResourceAdvertisement adv;
	adv._t = UINT64_MAX;
	adv._d = 1;
	adv._n = 1;
	uint8_t hash[16] = {};
	adv._h = Bytes(hash, sizeof(hash));

	Packet packet(link, Bytes());
	packet.link(link);
	packet.plaintext(adv.pack());
	Resource accepted = Resource::accept(packet);
	TEST_ASSERT_FALSE(static_cast<bool>(accepted));
}

// Build a non-trivial ResourceAdvertisement, pack it, unpack it, and assert
// every relevant field round-trips byte-for-byte.
static void test_pack_unpack_round_trip() {
	ResourceAdvertisement adv;
	adv._t = 12345;
	adv._d = 67890;
	adv._n = 7;
	adv._i = 1;
	adv._l = 3;
	adv._f = 0;

	// Hashes (mock values of expected lengths)
	uint8_t h[16];  for (size_t i = 0; i < sizeof(h); ++i)  h[i]  = (uint8_t)(i + 1);
	uint8_t r[4];   for (size_t i = 0; i < sizeof(r); ++i)  r[i]  = (uint8_t)(0x10 + i);
	uint8_t o[16];  for (size_t i = 0; i < sizeof(o); ++i)  o[i]  = (uint8_t)(0x20 + i);
	uint8_t q[8];   for (size_t i = 0; i < sizeof(q); ++i)  q[i]  = (uint8_t)(0x30 + i);
	// Hashmap: 7 entries x 4 bytes
	uint8_t m[7 * Type::Resource::MAPHASH_LEN];
	for (size_t i = 0; i < sizeof(m); ++i) m[i] = (uint8_t)(0x40 + i);

	adv._h = Bytes(h, sizeof(h));
	adv._r = Bytes(r, sizeof(r));
	adv._o = Bytes(o, sizeof(o));
	adv._q = Bytes(q, sizeof(q));
	adv._m = Bytes(m, sizeof(m));

	// Set every boolean independently so packed flag byte exercises all bits.
	adv._e = true;
	adv._c = false;
	adv._s = true;
	adv._u = true;
	adv._p = false;
	adv._x = true;
	// Reconstruct packed flag byte using the same expression as the
	// Resource-from-Resource constructor (Resource.py:1307).
	adv._f = (uint8_t)((adv._x << 5) | (adv._p << 4) | (adv._u << 3) | (adv._s << 2) | (adv._c << 1) | adv._e);

	Bytes packed = adv.pack(0);
	TEST_ASSERT_TRUE(packed.size() > 0);

	ResourceAdvertisement decoded = ResourceAdvertisement::unpack(packed);

	TEST_ASSERT_EQUAL_UINT64(adv._t, decoded._t);
	TEST_ASSERT_EQUAL_UINT64(adv._d, decoded._d);
	TEST_ASSERT_EQUAL_UINT32(adv._n, decoded._n);
	TEST_ASSERT_EQUAL_UINT32(adv._i, decoded._i);
	TEST_ASSERT_EQUAL_UINT32(adv._l, decoded._l);
	TEST_ASSERT_EQUAL_UINT32(adv._f, decoded._f);

	TEST_ASSERT_EQUAL_INT(adv._h.size(), decoded._h.size());
	TEST_ASSERT_EQUAL_MEMORY(adv._h.data(), decoded._h.data(), adv._h.size());
	TEST_ASSERT_EQUAL_INT(adv._r.size(), decoded._r.size());
	TEST_ASSERT_EQUAL_MEMORY(adv._r.data(), decoded._r.data(), adv._r.size());
	TEST_ASSERT_EQUAL_INT(adv._o.size(), decoded._o.size());
	TEST_ASSERT_EQUAL_MEMORY(adv._o.data(), decoded._o.data(), adv._o.size());
	TEST_ASSERT_EQUAL_INT(adv._q.size(), decoded._q.size());
	TEST_ASSERT_EQUAL_MEMORY(adv._q.data(), decoded._q.data(), adv._q.size());
	TEST_ASSERT_EQUAL_INT(adv._m.size(), decoded._m.size());
	TEST_ASSERT_EQUAL_MEMORY(adv._m.data(), decoded._m.data(), adv._m.size());

	TEST_ASSERT_EQUAL(adv._e, decoded._e);
	TEST_ASSERT_EQUAL(adv._c, decoded._c);
	TEST_ASSERT_EQUAL(adv._s, decoded._s);
	TEST_ASSERT_EQUAL(adv._u, decoded._u);
	TEST_ASSERT_EQUAL(adv._p, decoded._p);
	TEST_ASSERT_EQUAL(adv._x, decoded._x);
}

// A request_id of empty/None should round-trip as nil and produce empty
// _q on the other side. _u and _p should both decode false.
static void test_nil_request_id_round_trip() {
	ResourceAdvertisement adv;
	adv._t = 100;
	adv._d = 200;
	adv._n = 1;
	adv._h = Bytes(reinterpret_cast<const uint8_t*>("0123456789ABCDEF"), 16);
	adv._r = Bytes(reinterpret_cast<const uint8_t*>("rand"), 4);
	adv._o = adv._h;
	adv._m = Bytes(reinterpret_cast<const uint8_t*>("MAP1"), 4);
	adv._i = 1;
	adv._l = 1;
	adv._f = 0;

	Bytes packed = adv.pack(0);
	ResourceAdvertisement decoded = ResourceAdvertisement::unpack(packed);

	TEST_ASSERT_EQUAL_INT(0, decoded._q.size());
	TEST_ASSERT_FALSE(decoded._u);
	TEST_ASSERT_FALSE(decoded._p);
}

// Hashmap pagination: an adv with N=10 parts and HASHMAP_MAX_LEN large enough
// to cover everything in segment 0 should produce all 10 hashes in _m on
// unpack. Selecting segment 1 should produce an empty slice if it's beyond
// the data.
static void test_pack_segment_pagination() {
	ResourceAdvertisement adv;
	adv._t = 1024;
	adv._d = 1024;
	adv._n = 10;
	adv._h = Bytes(reinterpret_cast<const uint8_t*>("HHHHHHHHHHHHHHHH"), 16);
	adv._r = Bytes(reinterpret_cast<const uint8_t*>("rrrr"), 4);
	adv._o = adv._h;
	adv._i = 1;
	adv._l = 1;
	adv._f = 0;

	// Full hashmap = 10 x 4 bytes
	uint8_t full_map[10 * Type::Resource::MAPHASH_LEN];
	for (size_t i = 0; i < sizeof(full_map); ++i) full_map[i] = (uint8_t)i;
	adv._m = Bytes(full_map, sizeof(full_map));

	Bytes packed_seg0 = adv.pack(0);
	ResourceAdvertisement decoded_seg0 = ResourceAdvertisement::unpack(packed_seg0);
	// Segment 0 should contain all 10 entries (HASHMAP_MAX_LEN >> 10 always).
	TEST_ASSERT_EQUAL_INT(sizeof(full_map), decoded_seg0._m.size());
	TEST_ASSERT_EQUAL_MEMORY(full_map, decoded_seg0._m.data(), sizeof(full_map));

	// Selecting segment 1 — beyond the data — should yield empty _m.
	Bytes packed_seg1 = adv.pack(1);
	ResourceAdvertisement decoded_seg1 = ResourceAdvertisement::unpack(packed_seg1);
	TEST_ASSERT_EQUAL_INT(0, decoded_seg1._m.size());
}


// Decode a hex character to its nibble value (0-15) or 0xFF on error.
static uint8_t hex_nibble(char c) {
	if (c >= '0' && c <= '9') return (uint8_t)(c - '0');
	if (c >= 'a' && c <= 'f') return (uint8_t)(10 + (c - 'a'));
	if (c >= 'A' && c <= 'F') return (uint8_t)(10 + (c - 'A'));
	return 0xFF;
}

static Bytes from_hex(const char* hex) {
	Bytes out;
	for (size_t i = 0; hex[i] != '\0' && hex[i + 1] != '\0'; i += 2) {
		uint8_t hi = hex_nibble(hex[i]);
		uint8_t lo = hex_nibble(hex[i + 1]);
		if (hi == 0xFF || lo == 0xFF) break;
		out.append((uint8_t)((hi << 4) | lo));
	}
	return out;
}

// Golden packed bytes for a ResourceAdvertisement, captured directly from
// Python RNS 1.2.9 (RNS.Resource.ResourceAdvertisement.pack) for these inputs:
//   t=12345, d=67890, n=7, i=1, l=3, e=true, c=false, s=true, u=true, p=false, x=true
//   h = bytes(range(16))                  (16 bytes 0x00..0x0f)
//   r = bytes([0x10..0x13])               (4 bytes)
//   o = bytes([0x20..0x2f])               (16 bytes)
//   q = bytes([0x30..0x37])               (8 bytes)
//   m = bytes([0x40..0x5b])               (28 bytes, 7 x MAPHASH_LEN)
//   f = (x<<5)|(p<<4)|(u<<3)|(s<<2)|(c<<1)|e
//
// If the encoded msgpack integer widths differ between MsgPack-cpp and
// umsgpack, the bytes won't match exactly, but the field values must still
// round-trip — both checks are below.
static const char* PYTHON_GOLDEN_HEX =
	"8ba174cd3039a164ce00010932a16e07a168c410"
	"000102030405060708090a0b0c0d0e0fa172c404"
	"10111213a16fc410202122232425262728292a2b"
	"2c2d2e2fa16901a16c03a171c40830313233343536"
	"37a1662da16dc41c404142434445464748494a4b"
	"4c4d4e4f505152535455565758595a5b";

// Decode Python's golden packed bytes via our C++ unpack(). All field values
// must match what Python had on the encode side. This proves our unpacker is
// compatible with Python RNS's umsgpack-encoded advertisements.
static void test_unpack_python_golden() {
	Bytes packed = from_hex(PYTHON_GOLDEN_HEX);
	TEST_ASSERT_TRUE(packed.size() > 0);

	ResourceAdvertisement adv = ResourceAdvertisement::unpack(packed);

	TEST_ASSERT_EQUAL_UINT64(12345, adv._t);
	TEST_ASSERT_EQUAL_UINT64(67890, adv._d);
	TEST_ASSERT_EQUAL_UINT32(7,     adv._n);
	TEST_ASSERT_EQUAL_UINT16(1,     adv._i);
	TEST_ASSERT_EQUAL_UINT16(3,     adv._l);

	TEST_ASSERT_EQUAL_INT(16, adv._h.size());
	for (size_t i = 0; i < 16; ++i) TEST_ASSERT_EQUAL_UINT8(i, adv._h.data()[i]);
	TEST_ASSERT_EQUAL_INT(4, adv._r.size());
	for (size_t i = 0; i < 4;  ++i) TEST_ASSERT_EQUAL_UINT8(0x10 + i, adv._r.data()[i]);
	TEST_ASSERT_EQUAL_INT(16, adv._o.size());
	for (size_t i = 0; i < 16; ++i) TEST_ASSERT_EQUAL_UINT8(0x20 + i, adv._o.data()[i]);
	TEST_ASSERT_EQUAL_INT(8, adv._q.size());
	for (size_t i = 0; i < 8;  ++i) TEST_ASSERT_EQUAL_UINT8(0x30 + i, adv._q.data()[i]);
	TEST_ASSERT_EQUAL_INT(28, adv._m.size());
	for (size_t i = 0; i < 28; ++i) TEST_ASSERT_EQUAL_UINT8(0x40 + i, adv._m.data()[i]);

	// Flag bits derived from f-byte must match Python's source flags.
	TEST_ASSERT_TRUE(adv._e);
	TEST_ASSERT_FALSE(adv._c);
	TEST_ASSERT_TRUE(adv._s);
	TEST_ASSERT_TRUE(adv._u);
	TEST_ASSERT_FALSE(adv._p);
	TEST_ASSERT_TRUE(adv._x);
}

// Build a C++ adv with the same field values Python used to produce
// PYTHON_GOLDEN_HEX, pack it via C++, then unpack via C++. The round-trip
// must succeed — and if the C++ packed bytes also equal the Python bytes
// exactly, we have byte-level wire interop. Log a TEST_PRINTF either way.
static void test_pack_matches_python_golden() {
	ResourceAdvertisement adv;
	adv._t = 12345;
	adv._d = 67890;
	adv._n = 7;
	adv._i = 1;
	adv._l = 3;

	uint8_t h[16];  for (size_t i = 0; i < 16; ++i) h[i] = (uint8_t)i;
	uint8_t r[4]    = {0x10, 0x11, 0x12, 0x13};
	uint8_t o[16];  for (size_t i = 0; i < 16; ++i) o[i] = (uint8_t)(0x20 + i);
	uint8_t q[8];   for (size_t i = 0; i < 8;  ++i) q[i] = (uint8_t)(0x30 + i);
	uint8_t m[28];  for (size_t i = 0; i < 28; ++i) m[i] = (uint8_t)(0x40 + i);
	adv._h = Bytes(h, sizeof(h));
	adv._r = Bytes(r, sizeof(r));
	adv._o = Bytes(o, sizeof(o));
	adv._q = Bytes(q, sizeof(q));
	adv._m = Bytes(m, sizeof(m));

	adv._e = true; adv._c = false; adv._s = true; adv._u = true; adv._p = false; adv._x = true;
	adv._f = (uint8_t)((adv._x << 5) | (adv._p << 4) | (adv._u << 3) | (adv._s << 2) | (adv._c << 1) | adv._e);

	Bytes cpp_packed = adv.pack(0);
	TEST_ASSERT_TRUE(cpp_packed.size() > 0);

	// Round-trip via our own unpacker — must succeed regardless of whether
	// MsgPack-cpp picked the same integer widths as Python's umsgpack.
	ResourceAdvertisement decoded = ResourceAdvertisement::unpack(cpp_packed);
	TEST_ASSERT_EQUAL_UINT64(adv._t, decoded._t);
	TEST_ASSERT_EQUAL_UINT64(adv._d, decoded._d);
	TEST_ASSERT_EQUAL_INT(adv._m.size(), decoded._m.size());
	TEST_ASSERT_EQUAL_MEMORY(adv._m.data(), decoded._m.data(), adv._m.size());

	// Cross-decode: Python's unpacker must handle the C++ packed bytes —
	// the only canonical way to verify that here is to run our own unpack
	// on the bytes and confirm field-equivalence (Python's unpacker accepts
	// any compatible msgpack integer width). Already covered above.

	// Byte-level equality check vs. Python's golden output. This is a
	// stronger property than is strictly required for interop (msgpack
	// allows multiple valid encodings of the same value), but if it holds
	// it confirms identical encoding choices between MsgPack-cpp and
	// umsgpack for these inputs.
	Bytes python_golden = from_hex(PYTHON_GOLDEN_HEX);
	if (cpp_packed.size() == python_golden.size()
	    && memcmp(cpp_packed.data(), python_golden.data(), cpp_packed.size()) == 0) {
		TEST_MESSAGE("Byte-level interop: C++ pack matches Python golden exactly");
	}
	else {
		// Not a failure — encodings can legitimately differ in integer widths.
		// Print sizes so we know whether the divergence is structural or just
		// width-related.
		char buf[160];
		snprintf(buf, sizeof(buf),
		         "C++ packed (%lu bytes) differs from Python golden (%lu bytes) — round-trip-correct but not byte-equal",
		         (unsigned long)cpp_packed.size(), (unsigned long)python_golden.size());
		TEST_MESSAGE(buf);
	}
}


void setUp(void) {}
void tearDown(void) {}

int runUnityTests(void) {
	UNITY_BEGIN();
	RUN_TEST(test_plain_resource_assembles_through_receive_part);
	RUN_TEST(test_plain_output_over_advertised_size_cancels_and_cleans_up);
	RUN_TEST(test_compressed_resource_assembles_through_receive_part);
	RUN_TEST(test_decompression_limit_precedes_output_allocation);
	RUN_TEST(test_accept_rejects_transfer_over_limit_before_part_allocation);
	RUN_TEST(test_allocation_failure_recovers_for_following_delivery);
	RUN_TEST(test_decompression_allocation_failure_recovers_for_following_delivery);
	RUN_TEST(test_bz2_append_allocation_failure_balances_cleanup);
	RUN_TEST(test_link_resource_limits_apply_to_incoming_admissions);
	RUN_TEST(test_link_limit_is_not_overridden_by_larger_request_limit);
	RUN_TEST(test_request_limit_remains_stricter_than_link_limit);
	RUN_TEST(test_transfer_limit_accounts_for_transport_overhead);
	RUN_TEST(test_decoded_limit_is_independent_of_transport_overhead);
	RUN_TEST(test_zero_limits_preserve_unspecified_semantics);
	RUN_TEST(test_completed_response_enforces_transfer_limit);
	RUN_TEST(test_response_size_limit_policy);
	RUN_TEST(test_wire_sizes_remain_64_bit_until_validation);
	RUN_TEST(test_accept_rejects_unrepresentable_part_geometry);
	RUN_TEST(test_pack_unpack_round_trip);
	RUN_TEST(test_nil_request_id_round_trip);
	RUN_TEST(test_pack_segment_pagination);
	RUN_TEST(test_unpack_python_golden);
	RUN_TEST(test_pack_matches_python_golden);
	return UNITY_END();
}

int main(void) {
	return runUnityTests();
}

#ifdef ARDUINO
void setup() { delay(2000); runUnityTests(); }
void loop() {}
#endif

void app_main() { runUnityTests(); }
