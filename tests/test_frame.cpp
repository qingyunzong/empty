#include <algorithm>
#include <vector>

#include "amqplite/amqplite.hpp"
#include "test_framework.hpp"

using namespace amqplite;

namespace {

std::vector<uint8_t> build_publish(uint16_t channel,
                                   const std::string& exchange,
                                   const std::string& key,
                                   const std::vector<uint8_t>& body,
                                   uint64_t ttl_ms = 0) {
    FrameWriter writer;
    std::vector<uint8_t> out;
    auto method = FrameWriter::encode_basic_publish(0, exchange, key, false,
                                                     false);
    writer.write_method(channel, method, out);

    ContentHeader hdr;
    hdr.class_id = kClassBasic;
    hdr.body_size = body.size();
    hdr.properties.delivery_mode = 2;
    if (ttl_ms != 0) {
        hdr.properties.expiration = std::to_string(ttl_ms);
    }
    hdr.properties.headers = make_table();
    hdr.properties.headers->set("trace", std::string("yes"));
    std::vector<uint8_t> hp;
    encode_content_header_payload(hdr, hp);
    writer.write_frame(kFrameHeader, channel, hp, out);

    const std::size_t chunk = 4096;
    for (std::size_t off = 0; off < body.size(); off += chunk) {
        std::size_t n = std::min(chunk, body.size() - off);
        std::vector<uint8_t> part(body.begin() +
                                      static_cast<long>(off),
                                  body.begin() + static_cast<long>(off + n));
        writer.write_frame(kFrameBody, channel, part, out);
    }
    return out;
}

}  // namespace

TEST_CASE(frame_roundtrip_basic_publish) {
    std::vector<uint8_t> body(10000);
    for (std::size_t i = 0; i < body.size(); ++i) {
        body[i] = static_cast<uint8_t>(i & 0xff);
    }
    std::vector<uint8_t> wire = build_publish(1, "ex", "a.b.c", body, 5000);

    FrameAssembler assembler;
    std::vector<ChannelEvent> events;
    Error err = assembler.feed_bytes(wire.data(), wire.size(), events);
    CHECK(!err);
    CHECK_EQ(events.size(), 1u);
    CHECK(events[0].kind == ChannelEvent::Kind::kAssembled);
    const AssembledMessage& m = events[0].message;
    CHECK_EQ(m.channel, 1);
    CHECK_EQ(m.publish.exchange, std::string("ex"));
    CHECK_EQ(m.publish.routing_key, std::string("a.b.c"));
    CHECK_EQ(m.header.body_size, 10000u);
    CHECK_EQ(m.body.size(), 10000u);
    CHECK(m.body == body);
    CHECK_EQ(m.header.properties.delivery_mode, 2);
    CHECK_EQ(m.header.properties.expiration, std::string("5000"));
    const FieldValue* trace =
        m.header.properties.headers->find("trace");
    CHECK(trace != nullptr);
    CHECK_EQ(std::get<std::string>(*trace), std::string("yes"));
}

TEST_CASE(frame_streaming_byte_by_byte) {
    std::vector<uint8_t> wire = build_publish(1, "", "k", {1, 2, 3, 4});
    FrameAssembler assembler;
    std::vector<ChannelEvent> events;
    for (uint8_t byte : wire) {
        Error err = assembler.feed_bytes(&byte, 1, events);
        CHECK(!err);
    }
    CHECK_EQ(events.size(), 1u);
    CHECK(events[0].kind == ChannelEvent::Kind::kAssembled);
    CHECK_EQ(events[0].message.body,
             (std::vector<uint8_t>{1, 2, 3, 4}));
}

TEST_CASE(frame_heartbeat_and_marker) {
    FrameWriter writer;
    std::vector<uint8_t> hb;
    CHECK(!writer.write_heartbeat(hb));
    CHECK_EQ(hb.size(), 8u);
    CHECK_EQ(hb[0], kFrameHeartbeat);
    CHECK_EQ(hb[7], kFrameEnd);

    FrameAssembler assembler;
    std::vector<ChannelEvent> events;
    CHECK(!assembler.feed_bytes(hb.data(), hb.size(), events));
    CHECK_EQ(events.size(), 1u);
    CHECK(events[0].kind == ChannelEvent::Kind::kHeartbeat);

    hb[7] = 0x00;
    FrameAssembler bad;
    std::vector<ChannelEvent> dropped;
    Error err = bad.feed_bytes(hb.data(), hb.size(), dropped);
    CHECK_ERR(err, ErrorCode::kFrameEnd);
    CHECK(err.scope == ErrorScope::kConnection);
}

TEST_CASE(frame_multi_channel_interleave) {
    // Build each channel's frames individually, then interleave whole
    // frames (the real multiplexing unit) while also splitting every frame
    // across arbitrary feed() chunks to exercise the streaming reassembler.
    FrameWriter writer;
    auto make_frames = [&](uint16_t channel, uint8_t fill) {
        std::vector<std::vector<uint8_t>> frames;
        frames.push_back(FrameWriter::encode_basic_publish(
            0, "ex", "k", false, false));
        std::vector<uint8_t> method_wire;
        writer.write_method(channel, frames.back(), method_wire);
        frames.back() = method_wire;

        ContentHeader hdr;
        hdr.class_id = kClassBasic;
        hdr.body_size = 3000;
        std::vector<uint8_t> hp;
        encode_content_header_payload(hdr, hp);
        std::vector<uint8_t> header_wire;
        writer.write_frame(kFrameHeader, channel, hp, header_wire);
        frames.push_back(header_wire);

        std::vector<uint8_t> body(3000, fill);
        std::vector<uint8_t> body_wire;
        writer.write_frame(kFrameBody, channel, body, body_wire);
        frames.push_back(body_wire);
        return frames;
    };
    auto f1 = make_frames(1, 1);
    auto f2 = make_frames(2, 2);

    std::vector<uint8_t> mixed;
    for (std::size_t i = 0; i < f1.size(); ++i) {
        mixed.insert(mixed.end(), f1[i].begin(), f1[i].end());
        mixed.insert(mixed.end(), f2[i].begin(), f2[i].end());
    }

    FrameAssembler assembler;
    std::vector<ChannelEvent> events;
    for (std::size_t off = 0; off < mixed.size();) {
        std::size_t step = (off % 137) + 1;
        std::size_t n = std::min(step, mixed.size() - off);
        Error err = assembler.feed_bytes(mixed.data() + off, n, events);
        CHECK(!err);
        off += n;
    }
    CHECK_EQ(events.size(), 2u);
    std::size_t seen = 0;
    for (const ChannelEvent& ev : events) {
        CHECK(ev.kind == ChannelEvent::Kind::kAssembled);
        CHECK(ev.message.channel == 1 || ev.message.channel == 2);
        CHECK_EQ(ev.message.body.size(), 3000u);
        uint8_t expected = ev.message.channel == 1 ? 1 : 2;
        CHECK(std::all_of(ev.message.body.begin(), ev.message.body.end(),
                          [&](uint8_t b) { return b == expected; }));
        ++seen;
    }
    CHECK_EQ(seen, 2u);
}

TEST_CASE(frame_out_of_order_header) {
    FrameWriter writer;
    std::vector<uint8_t> out;
    ContentHeader hdr;
    hdr.class_id = kClassBasic;
    hdr.body_size = 4;
    std::vector<uint8_t> hp;
    encode_content_header_payload(hdr, hp);
    Error err = writer.write_frame(kFrameHeader, 1, hp, out);
    CHECK(!err);

    FrameAssembler assembler;
    std::vector<ChannelEvent> events;
    err = assembler.feed_bytes(out.data(), out.size(), events);
    CHECK_ERR(err, ErrorCode::kCommandInvalid);
    CHECK(err.scope == ErrorScope::kChannel);
    CHECK_EQ(err.channel, 1);
}

TEST_CASE(frame_out_of_order_body) {
    FrameWriter writer;
    std::vector<uint8_t> out;
    std::vector<uint8_t> body{9, 9};
    Error err = writer.write_frame(kFrameBody, 7, body, out);
    CHECK(!err);

    FrameAssembler assembler;
    std::vector<ChannelEvent> events;
    err = assembler.feed_bytes(out.data(), out.size(), events);
    CHECK_ERR(err, ErrorCode::kCommandInvalid);
    CHECK(err.scope == ErrorScope::kChannel);
}

TEST_CASE(frame_body_exceeds_declared_size) {
    FrameWriter writer;
    std::vector<uint8_t> out;
    auto method = FrameWriter::encode_basic_publish(0, "ex", "k", false,
                                                     false);
    writer.write_method(5, method, out);
    ContentHeader hdr;
    hdr.class_id = kClassBasic;
    hdr.body_size = 2;
    std::vector<uint8_t> hp;
    encode_content_header_payload(hdr, hp);
    writer.write_frame(kFrameHeader, 5, hp, out);
    std::vector<uint8_t> body{1, 2, 3};
    writer.write_frame(kFrameBody, 5, body, out);

    FrameAssembler assembler;
    std::vector<ChannelEvent> events;
    Error err = assembler.feed_bytes(out.data(), out.size(), events);
    CHECK_ERR(err, ErrorCode::kContentTooLarge);
    CHECK(err.scope == ErrorScope::kChannel);
}

TEST_CASE(frame_max_violation) {
    FrameWriter small(64);
    std::vector<uint8_t> out;
    std::vector<uint8_t> big(128, 0x55);
    Error err = small.write_frame(kFrameBody, 1, big, out);
    CHECK_ERR(err, ErrorCode::kFrameMax);
    CHECK(err.scope == ErrorScope::kConnection);

    FrameWriter normal;
    std::vector<uint8_t> wire;
    CHECK(!normal.write_frame(kFrameBody, 1, big, wire));
    FrameStreamReader reader(64);
    std::vector<Frame> frames;
    err = reader.feed(wire.data(), wire.size(), frames);
    CHECK_ERR(err, ErrorCode::kFrameMax);
    CHECK(err.scope == ErrorScope::kConnection);
}

TEST_CASE(frame_empty_body_publish_assembles_on_header) {
    FrameWriter writer;
    std::vector<uint8_t> out;
    auto method = FrameWriter::encode_basic_publish(0, "ex", "k", false,
                                                     false);
    writer.write_method(9, method, out);
    ContentHeader hdr;
    hdr.class_id = kClassBasic;
    hdr.body_size = 0;
    std::vector<uint8_t> hp;
    encode_content_header_payload(hdr, hp);
    writer.write_frame(kFrameHeader, 9, hp, out);

    FrameAssembler assembler;
    std::vector<ChannelEvent> events;
    CHECK(!assembler.feed_bytes(out.data(), out.size(), events));
    CHECK_EQ(events.size(), 1u);
    CHECK(events[0].kind == ChannelEvent::Kind::kAssembled);
    CHECK_EQ(events[0].message.channel, 9);
    CHECK(events[0].message.body.empty());
}

TEST_CASE(frame_field_table_roundtrip) {
    auto table = make_table();
    table->set("s", std::string("hello"));
    table->set("i", static_cast<int32_t>(-42));
    table->set("u", static_cast<uint32_t>(42));
    table->set("b", true);
    auto nested = make_table();
    nested->set("k", std::string("v"));
    table->set("nested", nested);

    std::vector<uint8_t> bytes;
    ByteWriter w(bytes);
    encode_table(w, *table);
    ByteReader r(bytes.data(), bytes.size());
    auto decoded = make_table();
    CHECK(decode_table(r, *decoded));
    CHECK(FieldTable::Equal(*table, *decoded));
}
