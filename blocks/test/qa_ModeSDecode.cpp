/*| role: tests the Mode S message decoder.
    why: every frame here is built field by field from the standard rather than copied from a capture. A case therefore
        states what the standard says, not what one recording happened to contain. The parity is the framer's business
        and this block reads its verdict, so a record carries a `crc_ok` key rather than a computed parity field.
    why: the compact position cases carry the published pair of Junzi Sun's "The 1090 MHz Riddle", address 40621D,
        whose position the book resolves to 52.25720 N 3.91937 E. That pins the pairing arithmetic against a figure
        worked outside this code rather than against a second implementation of RTCA DO-260B A.1.7.
*/
#include <boost/ut.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <format>
#include <memory_resource>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <adsb/ModeS.hpp>

#include <gnuradio-4.0/testing/TestSpans.hpp>

namespace qa_mode_s_decode {

using adsb::ModeSDecode;
using gr::blocks::testing::span::InputSpan;
using gr::blocks::testing::span::OutputSpan;

using Record = gr::DataSet<std::uint8_t>;

constexpr float kRate = 2.0e6f; /*| why: gives each record a rate, so its sample_start reads as a time */

/*| role: a long Mode S frame under construction, written by the standard's bit numbers: bit 1 is octet 0's top bit.
 */
struct Frame {
    std::vector<std::uint8_t> octets = std::vector<std::uint8_t>(14UZ, std::uint8_t{0});

    Frame& put(std::size_t first, std::size_t count, std::uint32_t value) {
        for (std::size_t i = 0UZ; i < count; ++i) {
            const std::size_t   bit  = first - 1UZ + i;
            const std::uint32_t one  = (value >> (count - 1UZ - i)) & 1U;
            const auto          mask = static_cast<std::uint8_t>(0x80U >> (bit % 8UZ));
            octets[bit / 8UZ]        = static_cast<std::uint8_t>((octets[bit / 8UZ] & static_cast<std::uint8_t>(~mask)) | (one != 0U ? mask : std::uint8_t{0}));
        }
        return *this;
    }
};

/*| role: an extended squitter of type code typeCode from address, with nothing else written yet.
 */
[[nodiscard]] Frame squitter(std::uint32_t address, std::uint32_t typeCode) {
    Frame frame;
    frame.put(1UZ, 5UZ, 17U);       // DF 17
    frame.put(6UZ, 3UZ, 5U);        // CA, the transponder capability
    frame.put(9UZ, 24UZ, address);  // AA, the announced address
    frame.put(33UZ, 5UZ, typeCode); // the ME field's type code
    return frame;
}

/*| role: the record the framer publishes for frame: the octets, and the account it gives of how they were taken.
    trap: `mode_s_format` is deliberately wrong here: the decoder re-asserts it from the octets, so a case that reads the
        right value back has shown the block reads the frame rather than the key.
*/
[[nodiscard]] Record recordOf(const Frame& frame, std::uint64_t sampleStart, std::optional<bool> crcOk = std::optional<bool>{true}, std::uint64_t sequence = 0ULL) {
    Record record;
    record.signal_values = frame.octets;
    record.extents.push_back(static_cast<std::int32_t>(record.signal_values.size()));
    record.signal_names.emplace_back("payload");
    record.signal_quantities.emplace_back("");
    record.signal_units.emplace_back("");
    record.timing_events.emplace_back();
    record.meta_information.emplace_back();

    gr::property_map& meta = record.meta_information[0UZ];
    meta.insert_or_assign(gr::property_map::key_type("trigger_name"), gr::pmt::Value(std::string("mode_s")));
    meta.insert_or_assign(gr::property_map::key_type("sample_start"), gr::pmt::Value(sampleStart));
    meta.insert_or_assign(gr::property_map::key_type("sequence"), gr::pmt::Value(sequence));
    meta.insert_or_assign(gr::property_map::key_type("sample_rate"), gr::pmt::Value(kRate));
    meta.insert_or_assign(gr::property_map::key_type("mode_s_format"), gr::pmt::Value(gr::Size_t{99}));
    meta.insert_or_assign(gr::property_map::key_type("crc_remainder"), gr::pmt::Value(gr::Size_t{0}));
    meta.insert_or_assign(gr::property_map::key_type("preamble_strong"), gr::pmt::Value(1.5f));
    if (crcOk.has_value()) {
        meta.insert_or_assign(gr::property_map::key_type("crc_ok"), gr::pmt::Value(*crcOk));
    }
    return record;
}

/*| role: what one `processBulk` of a decoder produced and counted.
 */
struct Decoded {
    std::vector<Record> records{};
    std::uint64_t       frames       = 0ULL;
    std::uint64_t       decoded      = 0ULL;
    std::uint64_t       positions    = 0ULL;
    std::uint64_t       pairsExpired = 0ULL;
    std::uint64_t       unchecked    = 0ULL;
    std::uint64_t       evicted      = 0ULL;
};

[[nodiscard]] Decoded decode(std::vector<Record> records, gr::property_map settings = {}) {
    ModeSDecode block(std::move(settings));
    boost::ut::expect(block.check({}).has_value());

    std::vector<Record> room(records.size());
    InputSpan<Record>   inSpan{std::span<const Record>(records)};
    OutputSpan<Record>  outSpan{std::span<Record>(room)};
    std::ignore = block.processBulk(inSpan, outSpan);

    Decoded result;
    result.records.assign(room.begin(), room.begin() + static_cast<std::ptrdiff_t>(outSpan.count));
    result.frames       = block.status.n_frames;
    result.decoded      = block.status.n_decoded;
    result.positions    = block.status.n_positions;
    result.pairsExpired = block.status.n_pairs_expired;
    result.unchecked    = block.status.n_unchecked;
    result.evicted      = block.status.n_evicted;
    return result;
}

[[nodiscard]] const gr::property_map& metaOf(const Decoded& decoded, std::size_t index) {
    static const gr::property_map empty{};
    return index < decoded.records.size() && !decoded.records[index].meta_information.empty() ? decoded.records[index].meta_information[0UZ] : empty;
}

template<typename T>
[[nodiscard]] std::optional<T> read(const gr::property_map& meta, std::string_view key) {
    const auto entry = meta.find(gr::property_map::key_type(key));
    if (entry == meta.end()) {
        return std::nullopt;
    }
    const T* value = entry->second.template get_if<T>();
    return value == nullptr ? std::nullopt : std::optional<T>{*value};
}

[[nodiscard]] std::optional<std::string> readText(const gr::property_map& meta, std::string_view key) {
    const std::optional<std::pmr::string> value = read<std::pmr::string>(meta, key);
    return value.has_value() ? std::optional<std::string>{std::string(*value)} : std::nullopt;
}

[[nodiscard]] std::string textOf(const gr::property_map& meta, std::string_view key) { return readText(meta, key).value_or(std::string("<absent>")); }

[[nodiscard]] bool has(const gr::property_map& meta, std::string_view key) { return meta.contains(gr::property_map::key_type(key)); }

/*| role: one half of a compact position pair: its CPR format (0 even, 1 odd) and its seventeen-bit encoded latitude
        and longitude, as an airborne position squitter carries them.
*/
struct CprHalf {
    std::uint32_t format;
    std::uint32_t latitude;
    std::uint32_t longitude;
};

/*| role: the ME fields of the book's pair, 8D40621D58C382D690C8AC2863A7 (even) and 8D40621D58C386435CC412692AD6 (odd).
 */
constexpr CprHalf kEven{0U, 93000U, 51372U};
constexpr CprHalf kOdd{1U, 74158U, 50194U};
constexpr double  kPairLatitude  = 52.25720; /*| why: the book's figure for the pair with the even half the later */
constexpr double  kPairLongitude = 3.91937;

/*| role: an airborne position squitter carrying half, altitude code ac12.
 */
[[nodiscard]] Frame positionFrame(std::uint32_t address, const CprHalf& half, std::uint32_t ac12) {
    Frame frame = squitter(address, 11U); // type code 11, an airborne position with barometric altitude
    frame.put(41UZ, 12UZ, ac12);
    frame.put(54UZ, 1UZ, half.format);
    frame.put(55UZ, 17UZ, half.latitude);
    frame.put(72UZ, 17UZ, half.longitude);
    return frame;
}

} // namespace qa_mode_s_decode

using namespace qa_mode_s_decode;

const boost::ut::suite<"adsb"> modeSTests = [] {
    using namespace boost::ut;

    "an identification message names the aircraft, and the format is read from the octets not the key"_test = [] {
        // RTCA DO-260B 2.2.3.2: type code 4, an emitter category and eight six-bit characters spelling `AAL160  `
        constexpr std::array<std::uint32_t, 8UZ> kCharacters{1U, 1U, 12U, 49U, 54U, 48U, 32U, 32U};
        Frame                                    frame = squitter(0xAB0969U, 4U);
        frame.put(38UZ, 3UZ, 3U);
        for (std::size_t i = 0UZ; i < kCharacters.size(); ++i) {
            frame.put(41UZ + 6UZ * i, 6UZ, kCharacters[i]);
        }

        const Decoded           decoded = decode({recordOf(frame, 59'562'000ULL)});
        const gr::property_map& meta    = metaOf(decoded, 0UZ);
        expect(eq(decoded.records.size(), 1UZ));
        expect(eq(decoded.decoded, 1ULL));
        expect(eq(textOf(meta, "protocol"), std::string("mode_s/adsb")));
        expect(eq(read<gr::Size_t>(meta, "mode_s_format").value_or(0U), gr::Size_t{17}));
        expect(eq(textOf(meta, "mode_s_icao"), std::string("AB0969")));
        expect(eq(read<gr::Size_t>(meta, "adsb_type_code").value_or(0U), gr::Size_t{4}));
        expect(eq(textOf(meta, "adsb_message"), std::string("identification")));
        expect(eq(textOf(meta, "adsb_callsign"), std::string("AAL160")));
        expect(eq(read<gr::Size_t>(meta, "adsb_emitter_category").value_or(0U), gr::Size_t{3}));

        // the framer's own facts cross beneath the decode, and the payload is the frame it was given
        expect(eq(read<std::uint64_t>(meta, "sample_start").value_or(0ULL), 59'562'000ULL));
        expect(eq(read<float>(meta, "sample_rate").value_or(0.f), kRate));
        expect(eq(textOf(meta, "trigger_name"), std::string("mode_s")));
        expect(std::ranges::equal(decoded.records[0UZ].signal_values, frame.octets));
    };

    "the twenty-five foot altitude field decodes where its Q bit is set"_test = [] {
        // RTCA DO-260B 2.2.3.2: Q set, the remaining eleven bits are 25 ft increments offset by -1000 ft.
        // 39 000 ft is increment 1600, whose eleven bits sit either side of the Q bit at field position 8.
        constexpr std::uint32_t kIncrements = 1600U;
        constexpr std::uint32_t kAltitude   = ((kIncrements >> 4U) << 5U) | (1U << 4U) | (kIncrements & 0x0FU);

        const Decoded           decoded = decode({recordOf(positionFrame(0xAB0969U, kEven, kAltitude), 0ULL)});
        const gr::property_map& meta    = metaOf(decoded, 0UZ);
        expect(eq(read<std::int32_t>(meta, "adsb_altitude_ft").value_or(0), 39000));
        expect(read<bool>(meta, "adsb_altitude_q").value_or(false));
        expect(eq(textOf(meta, "adsb_message"), std::string("airborne_position")));
    };

    "the hundred foot code decodes where the Q bit is clear, which transponders in service still send"_test = [] {
        // ICAO Annex 10 Volume IV, the AC code with Q clear. 0x2E2 is C1 C2 C4 = 011 over a 500 ft step of 9: the
        // step is odd, so the C digit counts the other way and 2 reads as 4, giving 500*9 + 400 - 1300 = 3600 ft.
        const Decoded           decoded = decode({recordOf(positionFrame(0xAA1BAAU, kEven, 0x2E2U), 0ULL)});
        const gr::property_map& meta    = metaOf(decoded, 0UZ);
        expect(eq(read<std::int32_t>(meta, "adsb_altitude_ft").value_or(0), 3600));
        expect(!read<bool>(meta, "adsb_altitude_q").value_or(true));
    };

    "an even and an odd half resolve the position they were encoded from, to the format's own resolution"_test = [] {
        // the odd half first and the even one a second later, the book's order; 2^-17 of a zone is about 4.6e-5
        // degrees, which bounds what may be asked back
        const Decoded decoded = decode({recordOf(positionFrame(0x40621DU, kOdd, 0xC38U), 0ULL), //
            recordOf(positionFrame(0x40621DU, kEven, 0xC38U), static_cast<std::uint64_t>(kRate), std::optional<bool>{true}, 1ULL)});

        expect(eq(decoded.records.size(), 2UZ));
        expect(eq(decoded.positions, 1ULL));

        // the first half names no position and says so by carrying its own encoded coordinates and nothing more
        const gr::property_map& first = metaOf(decoded, 0UZ);
        expect(!has(first, "adsb_latitude"));
        expect(eq(read<gr::Size_t>(first, "adsb_cpr_format").value_or(9U), gr::Size_t{1}));
        expect(eq(read<gr::Size_t>(first, "adsb_cpr_latitude").value_or(0U), gr::Size_t{kOdd.latitude}));
        expect(eq(read<gr::Size_t>(first, "adsb_cpr_longitude").value_or(0U), gr::Size_t{kOdd.longitude}));

        const gr::property_map& second = metaOf(decoded, 1UZ);
        expect(std::abs(read<double>(second, "adsb_latitude").value_or(0.0) - kPairLatitude) < 1.0e-4) << read<double>(second, "adsb_latitude").value_or(0.0);
        expect(std::abs(read<double>(second, "adsb_longitude").value_or(0.0) - kPairLongitude) < 1.0e-4) << read<double>(second, "adsb_longitude").value_or(0.0);
    };

    "a half with no complement names no position, and a pair older than the limit is refused"_test = [] {
        // one odd half alone: the encoded coordinates cross, the position does not
        const Decoded lone = decode({recordOf(positionFrame(0x400000U, kOdd, 0xC90U), 0ULL)});
        expect(eq(lone.positions, 0ULL));
        expect(eq(lone.pairsExpired, 0ULL));
        expect(!has(metaOf(lone, 0UZ), "adsb_latitude"));
        expect(has(metaOf(lone, 0UZ), "adsb_cpr_longitude"));

        // the two halves twenty seconds apart against a ten second limit: counted as expired and not resolved
        const auto    twenty  = static_cast<std::uint64_t>(20.0 * static_cast<double>(kRate));
        const Decoded expired = decode({recordOf(positionFrame(0x400000U, kOdd, 0xC90U), 0ULL), //
                                           recordOf(positionFrame(0x400000U, kEven, 0xC90U), twenty, std::optional<bool>{true}, 1ULL)},
            {{"pair_seconds", 10.f}});
        expect(eq(expired.positions, 0ULL));
        expect(eq(expired.pairsExpired, 1ULL));
        expect(!has(metaOf(expired, 1UZ), "adsb_latitude"));

        // the same pair inside a limit that admits it does resolve, so the refusal was the limit and not the pair
        const Decoded admitted = decode({recordOf(positionFrame(0x400000U, kOdd, 0xC90U), 0ULL), //
                                            recordOf(positionFrame(0x400000U, kEven, 0xC90U), twenty, std::optional<bool>{true}, 1ULL)},
            {{"pair_seconds", 30.f}});
        expect(eq(admitted.positions, 1ULL));
        expect(std::abs(read<double>(metaOf(admitted, 1UZ), "adsb_latitude").value_or(0.0) - kPairLatitude) < 1.0e-4);
    };

    "the ground referenced velocity message gives a speed, a track and a vertical rate"_test = [] {
        // RTCA DO-260B 2.2.3.2 type code 19 subtype 1: east and north components, each one greater than the value it
        // states, with a sign bit before it; the vertical rate is 64 ft/min a count, its source bit set for
        // barometric. 300 kt east and 200 kt south is 360.6 kt on a track of 123.7 degrees.
        Frame frame = squitter(0xA9A901U, 19U);
        frame.put(38UZ, 3UZ, 1U);
        frame.put(46UZ, 1UZ, 0U).put(47UZ, 10UZ, 301U);                  // east, 300 kt
        frame.put(57UZ, 1UZ, 1U).put(58UZ, 10UZ, 201U);                  // south, 200 kt
        frame.put(68UZ, 1UZ, 1U).put(69UZ, 1UZ, 1U).put(70UZ, 9UZ, 17U); // barometric, down, 1024 ft/min

        const Decoded           decoded = decode({recordOf(frame, 29'092'000ULL)});
        const gr::property_map& meta    = metaOf(decoded, 0UZ);
        expect(eq(textOf(meta, "adsb_message"), std::string("airborne_velocity")));
        expect(eq(read<gr::Size_t>(meta, "adsb_velocity_subtype").value_or(0U), gr::Size_t{1}));
        expect(std::abs(read<double>(meta, "adsb_ground_speed_kt").value_or(0.0) - std::hypot(300.0, 200.0)) < 1.0e-9);
        expect(std::abs(read<double>(meta, "adsb_track_deg").value_or(0.0) - 123.69006752598) < 1.0e-6);
        expect(eq(read<std::int32_t>(meta, "adsb_vertical_rate_fpm").value_or(0), -1024));
        expect(eq(textOf(meta, "adsb_vertical_rate_source"), std::string("barometric")));
        expect(!has(meta, "adsb_airspeed_kt"));
    };

    "the air referenced velocity message gives an airspeed and a heading, and the supersonic subtype scales both"_test = [] {
        Frame frame = squitter(0xA9A901U, 19U);
        frame.put(38UZ, 3UZ, 3U);                                       // subtype 3, air referenced, subsonic
        frame.put(46UZ, 1UZ, 1U).put(47UZ, 10UZ, 256U);                 // heading available, a quarter turn from north
        frame.put(57UZ, 1UZ, 0U).put(58UZ, 10UZ, 251U);                 // indicated airspeed, 250 kt
        frame.put(68UZ, 1UZ, 0U).put(69UZ, 1UZ, 0U).put(70UZ, 9UZ, 2U); // geometric, up, 64 ft/min

        const Decoded           decoded = decode({recordOf(frame, 0ULL)});
        const gr::property_map& meta    = metaOf(decoded, 0UZ);
        expect(eq(read<gr::Size_t>(meta, "adsb_velocity_subtype").value_or(0U), gr::Size_t{3}));
        expect(std::abs(read<double>(meta, "adsb_airspeed_kt").value_or(0.0) - 250.0) < 1.0e-9);
        expect(eq(textOf(meta, "adsb_airspeed_type"), std::string("ias")));
        expect(std::abs(read<double>(meta, "adsb_heading_deg").value_or(0.0) - 90.0) < 1.0e-9);
        expect(eq(read<std::int32_t>(meta, "adsb_vertical_rate_fpm").value_or(0), 64));
        expect(eq(textOf(meta, "adsb_vertical_rate_source"), std::string("geometric")));
        expect(!has(meta, "adsb_ground_speed_kt"));
    };

    "a frame the parity did not vouch for crosses undecoded, and the next one decodes"_test = [] {
        Frame velocity = squitter(0xA9A901U, 19U);
        velocity.put(38UZ, 3UZ, 1U).put(46UZ, 1UZ, 0U).put(47UZ, 10UZ, 301U).put(57UZ, 1UZ, 0U).put(58UZ, 10UZ, 201U);

        const Decoded decoded = decode({recordOf(velocity, 0ULL, std::optional<bool>{false}), // a long frame whose remainder was not zero
            recordOf(velocity, 100ULL, std::optional<bool>{}),                                // a short-format nomination, which carries no parity
            recordOf(velocity, 200ULL)});
        expect(eq(decoded.records.size(), 3UZ));
        expect(eq(decoded.unchecked, 2ULL));
        expect(eq(decoded.decoded, 1ULL));

        constexpr std::array<std::pair<std::size_t, std::string_view>, 2UZ> kRefused{{{0UZ, "mode_s/unchecked"}, {1UZ, "mode_s/short"}}};
        for (const auto& [index, protocol] : kRefused) {
            const gr::property_map& meta = metaOf(decoded, index);
            expect(eq(textOf(meta, "protocol"), std::string(protocol)));
            expect(!has(meta, "mode_s_icao"));
            expect(!has(meta, "adsb_type_code"));
            expect(!has(meta, "adsb_ground_speed_kt"));
            // the framer's own account crosses whole, including the key this block would have re-asserted
            expect(eq(read<gr::Size_t>(meta, "mode_s_format").value_or(0U), gr::Size_t{99}));
            expect(std::ranges::equal(decoded.records[index].signal_values, velocity.octets));
        }
        expect(eq(textOf(metaOf(decoded, 2UZ), "protocol"), std::string("mode_s/adsb")));
    };

    "the pairing table is bounded, and the address it gives up is the one least recently seen"_test = [] {
        // three addresses through a table that holds two: the first is gone by the time its odd half arrives
        std::vector<Record> records;
        records.push_back(recordOf(positionFrame(0x000001U, kOdd, 0xC90U), 0ULL));
        records.push_back(recordOf(positionFrame(0x000002U, kOdd, 0xC90U), 100ULL, std::optional<bool>{true}, 1ULL));
        records.push_back(recordOf(positionFrame(0x000003U, kOdd, 0xC90U), 200ULL, std::optional<bool>{true}, 2ULL));
        records.push_back(recordOf(positionFrame(0x000001U, kEven, 0xC90U), 300ULL, std::optional<bool>{true}, 3ULL));
        records.push_back(recordOf(positionFrame(0x000003U, kEven, 0xC90U), 400ULL, std::optional<bool>{true}, 4ULL));

        const Decoded decoded = decode(std::move(records), {{"table_size", gr::Size_t{2}}});
        expect(eq(decoded.evicted, 2ULL));   // one to admit the third address, one to admit the first back
        expect(eq(decoded.positions, 1ULL)); // only the address still held when its complement arrived
        expect(!has(metaOf(decoded, 3UZ), "adsb_latitude"));
        expect(has(metaOf(decoded, 4UZ), "adsb_latitude"));
    };
};

int main() { /* not needed for UT */ }
