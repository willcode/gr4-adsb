#ifndef GR4ADSB_ADSB_PPM_FRAMER_HPP
#define GR4ADSB_ADSB_PPM_FRAMER_HPP

#include <algorithm>
#include <cmath>
#include <complex>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <format>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gnuradio-4.0/Block.hpp>
#include <gnuradio-4.0/BlockRegistry.hpp>
#include <gnuradio-4.0/DataSet.hpp>
#include <gnuradio-4.0/Port.hpp>
#include <gnuradio-4.0/Tag.hpp>
#include <gnuradio-4.0/annotated.hpp>

#include <gnuradio-4.0/algorithm/digital/Ppm.hpp>

#include <adsb/BlockLabels.hpp>
#include <adsb/PpmConsume.hpp>

namespace adsb {

using gr::Annotated;
using gr::Async;
using gr::Block;
using gr::DataSet;
using gr::Doc;
using gr::InputSpanLike;
using gr::Limits;
using gr::Max;
using gr::Min;
using gr::NoTagPropagation;
using gr::OutputSpanLike;
using gr::Over;
using gr::PortIn;
using gr::PortOut;
using gr::property_map;
using gr::Unit;
using gr::Visible;
namespace pmt  = gr::pmt;
namespace work = gr::work;

namespace detail {

/*| contract: the key a sample-rate tag carries on the core at hand, as gr::tag::put writes it for
        gr::tag::SAMPLE_RATE: gr:sample_rate on a core that files its reserved keys under gr:, the bare sample_rate
        on one that does not.
*/
[[nodiscard]] inline const std::string& rateTagKey() {
    static const std::string key = [] {
        property_map probe;
        gr::tag::put(probe, gr::tag::SAMPLE_RATE, 0.F);
        return std::string(std::string_view(probe.begin()->first));
    }();
    return key;
}

} // namespace detail

GR_REGISTER_BLOCK(adsb::PpmFramer, [T], [ float, std::complex<float> ])

/*| role: the first block of the receive chain after the source (or its magnitude stage). Runs
        gr::digital::PpmScanner over the sample stream and publishes one DataSet<uint8_t> record per frame. The
        kernel decides what a frame is; this block sizes it from the rate, holds the undecided samples across
        calls, builds the records and carries onto each the tags that fell inside its frame.
    frame: T is float for a magnitude stream (|x|, not |x|^2) or std::complex<float> for the samples; the
        Description states the phase search, which only the complex instantiation runs.
    contract: a record's items are the frame's octets. Its metadata: trigger_name (frame_label), protocol (the
        profile; ModeSDecode writes its own sub-kind over it), sample_start (absolute index of the first data
        sample), sequence, sample_rate (the rate in force), mode_s_format, crc_remainder, crc_ok (long frames
        only), preamble_strong, preamble_weak and sample_phase. The frame's timing is sample_start + sample_phase
        on either instantiation.
    contract: an input tag that falls inside a published frame's span, preamble included, becomes a timing event
        on its record, at an index relative to sample_start (negative on the preamble). Every other tag is
        counted in n_tags_dropped. The block propagates no tags itself.
    contract: the rate must be an even integer multiple of 1 MHz, so a half-microsecond slot is a whole number of
        samples. A sample-rate tag (detail::rateTagKey()) of such a value replaces the rate from its sample on; any
        other float value is counted in n_rate_refused and the previous rate stands, and a tag whose value is not a
        float is ignored. checkSettings refuses a sample_rate setting of any other value, and a profile other than
        mode_s; both are required, so a block given neither is not ready.
    contract: by default only admitted long frames (remainder zero) are published. emit_unchecked adds long frames
        with a nonzero remainder; emit_short adds short frames, which carry no self-checking parity.
    contract: every batch of settings changes, start() and reset() rebuild the scanner and clear the held samples,
        held tags, sequence and every counter. A refused value leaves the settings and the scanner as they were.
    contract: after a rebuild the next call takes the working buffer's index from the stream, so sample_start
        and tag positions stay absolute across a settings change.
    verified-by: qa_PpmFramer "a settings change mid-stream keeps sample_start and tags on the stream's index"
    contract: the counters are complete after every processBulk() call. n_samples counts samples consumed;
        n_candidates positions that passed the coarse test; n_nominations positions that passed threshold;
        n_admitted, n_crc_failed and n_short_format the scanner's outcomes; n_published records produced, also while
        out is unconnected; n_tags_dropped tags in no published frame, those still held included; n_rate_refused the
        refused rate tags; n_tail_dropped samples whose window never completed, those still held included;
        n_overrun_dropped samples dropped at the working buffer's bound. They are Status values: a host reads them
        with get(), the block's own thread through status.
    verified-by: qa_PpmFramer "the anchor decodes identically at every chunking"
    verified-by: qa_PpmFramer "an admitted frame contains its own window and a refused one yields a sample"
    verified-by: qa_PpmFramer "the rate sets the slot width, and a rate that is not a whole slot is refused"
    verified-by: qa_PpmFramer "tags inside a frame become timing events, and the rest are counted dropped"
    verified-by: qa_PpmFramer "the counters are complete after every call, and stop() only reports them"
    verified-by: qa_PpmFramer "a frame that falls between two samples"
*/
template<typename T>
requires(std::same_as<T, float> || std::same_as<T, std::complex<float>>)
struct PpmFramer : Block<PpmFramer<T>, NoTagPropagation> {
    static constexpr bool kAligns = std::same_as<T, std::complex<float>>;

    using Description = Doc<R""(
@brief Reads pulse-position frames from a magnitude or complex stream and publishes one `DataSet<uint8_t>` per frame.

`profile` selects the framing. `mode_s` is ICAO Annex 10 Volume IV's 1090 MHz reply: preamble pulses at 0.0, 1.0,
3.5 and 4.5 microseconds, data from 8.0, and a frame of 56 or 112 bits chosen by the downlink format's top bit.

At `float` the input is magnitude, `|x|` rather than `|x|^2`, and `threshold` is a ratio of magnitudes;
`gr::blocks::math::Abs<std::complex<float>>` produces such a stream on its `out` port.

At `std::complex<float>` the block decides every position at the sub-sample phase its preamble sits on. A position
first passes a coarse test at `threshold * coarse_ratio`, and the block re-tests it at `phase_steps` offsets
spanning one sample period. The offset whose least pulse slot stands highest above its greatest gap slot decides
both the nomination and the bits, and travels on the record as `sample_phase`: a frame's timing is
`sample_start + sample_phase`. Only this instantiation reads `phase_steps` and `coarse_ratio`.

`sample_rate` must be an even integer multiple of 1 MHz, so that a half-microsecond slot spans a whole number of
samples. A sample-rate tag overrides the setting for the samples after it; a tagged rate of any other value is a
counted refusal that leaves the previous rate standing.

The parity is checked here because the remainder decides containment: an admitted frame consumes its whole window
and the search nominates no position inside it, while every other nomination advances the search by one sample. The
remainder travels on every record: zero on an admitted frame, and the aircraft address on the formats that transmit
the parity XORed with one. `emit_short` and `emit_unchecked` ask for the two kinds the block otherwise holds back:
short frames, which carry no self-checking parity, and CRC-failed long frames.

The samples not yet decided sit in a buffer whose bound `start()` fixes from the rate and the framing. Samples past
that bound are dropped and counted, oldest first.
)"">;
#ifdef GR4ADSB_BLOCK_LABELS
    static constexpr auto attributes = gr::block::describe(1U, kFamilyLabel, gr::block::labels::role::processor);
#endif

    PortIn<T>                             in;
    PortOut<DataSet<std::uint8_t>, Async> out;

    struct Settings {
        Annotated<float, Unit<"Hz">, Doc<"required input sample rate, an even integer multiple of 1 MHz">, Visible>                   sample_rate = 0.F;
        Annotated<std::string, Doc<"required pulse-position framing; 'mode_s'">, Visible>                                             profile{};
        Annotated<float, Doc<"nomination ratio, least pulse slot to greatest gap slot">, Limits<Over<1.F>>, Visible>                  threshold      = 2.F;
        Annotated<gr::Size_t, Doc<"sub-sample offsets per candidate; complex instantiation only">, Limits<Min<1U>>, Visible>          phase_steps    = 8U;
        Annotated<float, Doc<"threshold fraction for the integer-position test; complex only">, Limits<Over<0.F>, Max<1.F>>, Visible> coarse_ratio   = 0.5F;
        Annotated<bool, Doc<"publish short-format nominations">>                                                                      emit_short     = false;
        Annotated<bool, Doc<"publish long frames whose remainder is nonzero">>                                                        emit_unchecked = false;
        Annotated<std::string, Doc<"frame label written under the record's trigger_name key">>                                        frame_label    = std::string("mode_s");

        GR_MAKE_REFLECTABLE(Settings, sample_rate, profile, threshold, phase_steps, coarse_ratio, emit_short, emit_unchecked, frame_label);
    } settings;

    struct Status {
        std::uint64_t n_samples         = 0ULL;
        std::uint64_t n_candidates      = 0ULL;
        std::uint64_t n_nominations     = 0ULL;
        std::uint64_t n_admitted        = 0ULL;
        std::uint64_t n_crc_failed      = 0ULL;
        std::uint64_t n_short_format    = 0ULL;
        std::uint64_t n_published       = 0ULL;
        std::uint64_t n_tags_dropped    = 0ULL;
        std::uint64_t n_rate_refused    = 0ULL;
        std::uint64_t n_tail_dropped    = 0ULL;
        std::uint64_t n_overrun_dropped = 0ULL;

        GR_MAKE_REFLECTABLE(Status, n_samples, n_candidates, n_nominations, n_admitted, n_crc_failed, n_short_format, n_published, n_tags_dropped, n_rate_refused, n_tail_dropped, n_overrun_dropped);
    } status;

    GR_MAKE_REFLECTABLE(PpmFramer, in, out, settings, status);

    /*| role: an input tag held until no later frame can contain it.
        frame: at is the absolute input index; used is set once a published frame's span carried it.
    */
    struct Pending {
        std::size_t  at   = 0UZ;
        bool         used = false;
        property_map map{};
    };

    /*| frame: a tag of the current call, at its index in the span, with the map borrowed from the span.
     */
    struct Arriving {
        std::size_t         at  = 0UZ;
        const property_map* map = nullptr;
    };

    /*| invariant: at most kPendingCap tags are held; a tag arriving at the bound is counted dropped. Several tags
            may share one index.
    */
    static constexpr std::size_t kPendingCap = 4096UZ;
    /*| invariant: after each call the working buffer holds at most one window plus kWorkReserve samples; past that
            the oldest are dropped (n_overrun_dropped). start() reserves that much; a span arriving on a full buffer,
            or a rate raised by a tag, grows it once.
        verified-by: qa_PpmFramer "the working buffer is bounded when the sink stops taking records"
    */
    static constexpr std::size_t kWorkReserve = 1UZ << 16U;

    gr::digital::PpmConfig  _framing{};
    gr::digital::PpmScanner _scanner{};
    /*| frame: _retired banks the kernel's counts from earlier rates, since prepare() zeroes the kernel's own.
            _work is the undecided input; _mags its magnitudes index for index, empty at float. _workStart is the
            absolute index of _work[0]; _anchor says the next call sets it from the stream, as after a rebuild.
            _slot is samples per half-microsecond slot at _rate, the rate in force.
            _tailBanked and _tagsBanked are drops already final; the counters add what is still held.
    */
    gr::digital::PpmCounters _retired{};
    std::vector<T>           _work{};
    std::vector<float>       _mags{};
    std::size_t              _workStart = 0UZ;
    bool                     _anchor    = true;
    std::size_t              _slot      = 0UZ;
    float                    _rate      = 0.F;
    std::vector<Pending>     _pending{};
    std::vector<Arriving>    _arriving{};
    std::uint64_t            _sequence   = 0ULL;
    std::uint64_t            _tailBanked = 0ULL;
    std::uint64_t            _tagsBanked = 0ULL;

    std::optional<gr::Refused> checkSettings(const Settings& s) const {
        if (s.profile.value != std::string_view("mode_s")) {
            return gr::Refused(s.profile, "must be 'mode_s'; the setting is required");
        }
        if (slotsFor(s.sample_rate.value) == 0UZ) {
            return gr::Refused(s.sample_rate, "must be an even integer multiple of 1 MHz");
        }
        return std::nullopt;
    }

    /*| contract: checkSettings admits only framings the kernel takes; a kernel refusal fails sample_rate, and in
            start() or reset() it throws.
    */
    void applySettings(const Settings& s) {
        if (std::expected<void, gr::Error> built = rebuild(s); !built) {
            this->fail(s.sample_rate, built.error().message);
        }
    }

    void start() {
        rebuildOrThrow();
        _work.reserve(_scanner.phasedWindowSamples() + kWorkReserve);
        if constexpr (kAligns) {
            _mags.reserve(_scanner.phasedWindowSamples() + kWorkReserve);
        }
        _pending.reserve(kPendingCap);
    }

    void reset() { rebuildOrThrow(); }

    void rebuildOrThrow() {
        if (std::expected<void, gr::Error> built = rebuild(settings); !built) {
            throw gr::exception(built.error().message);
        }
    }

    /*| contract: prepares a new kernel first and commits it and the reset state last, so a refusal leaves the
            block as it ran.
    */
    [[nodiscard]] std::expected<void, gr::Error> rebuild(const Settings& s) {
        gr::digital::PpmScanner next{};
        arm(next, s);
        const gr::digital::PpmConfig framing = gr::digital::modeS();
        const std::size_t            slot    = slotsFor(s.sample_rate.value);
        if (std::expected<void, gr::Error> prepared = next.prepare(framing, slot); !prepared) {
            return prepared;
        }

        _scanner = std::move(next);
        _framing = framing;
        _slot    = slot;
        _rate    = s.sample_rate.value;
        _work.clear();
        _mags.clear();
        _pending.clear();
        _workStart  = 0UZ;
        _anchor     = true;
        _sequence   = 0ULL;
        status      = Status{};
        _tailBanked = _tagsBanked = 0ULL;
        _retired                  = gr::digital::PpmCounters{};
        return {};
    }

    /*| contract: puts the nomination settings onto the kernel; call before prepare(), which sizes the
            interpolator from them.
        why: a magnitude stream has nothing to interpolate, so the float instantiation searches one offset, the
            integer positions.
    */
    static void arm(gr::digital::PpmScanner& scanner, const Settings& s) {
        scanner.threshold   = s.threshold.value;
        scanner.phaseSteps  = kAligns ? static_cast<std::size_t>(s.phase_steps.value) : 1UZ;
        scanner.coarseRatio = kAligns ? s.coarse_ratio.value : 1.F;
    }

    [[nodiscard]] work::Status processBulk(InputSpanLike auto& inSpan, OutputSpanLike auto& outSpan) {
        /*| contract: an unconfigured scanner returns ERROR and consumes nothing, rather than scan under an
                arbitrary framing.
        */
        if (!_scanner.configured()) {
            std::ignore = inSpan.consume(0UZ);
            outSpan.publish(0UZ);
            return work::Status::ERROR;
        }
        const bool        outConnected = outSpan.isConnected;
        const std::size_t room         = outConnected ? outSpan.size() : std::numeric_limits<std::size_t>::max();
        if (room == 0UZ) {
            std::ignore = inSpan.consume(0UZ);
            outSpan.publish(0UZ);
            return work::Status::INSUFFICIENT_OUTPUT_ITEMS;
        }

        if (_anchor) {
            _workStart = inSpan.streamIndex;
            _anchor    = false;
        }
        _arriving.clear();
        for (const auto& [relIndex, tagMap] : inSpan.tags()) {
            /*| trap: a block that holds samples across calls is shown an earlier call's tag again at a negative
                    index; it is already held.
            */
            if (relIndex >= 0 && static_cast<std::size_t>(relIndex) < inSpan.size()) {
                _arriving.push_back({static_cast<std::size_t>(relIndex), &tagMap.get()});
            }
        }
        std::ranges::stable_sort(_arriving, std::ranges::less{}, &Arriving::at);
        for (const Arriving& tag : _arriving) {
            if (_pending.size() >= kPendingCap) {
                ++_tagsBanked;
                continue;
            }
            _pending.push_back({inSpan.streamIndex + tag.at, false, *tag.map});
        }

        std::size_t onOut = 0UZ;
        const auto  sink  = [&](const gr::digital::PpmFrame& frame) {
            const bool publish = frame.admitted()                                                                    //
                                 || (frame.outcome == gr::digital::PpmOutcome::CrcFailed && settings.emit_unchecked) //
                                 || (frame.outcome == gr::digital::PpmOutcome::ShortFormat && settings.emit_short);
            if (!publish || onOut >= room) {
                return;
            }
            DataSet<std::uint8_t> record = buildRecord(frame);
            if (outConnected) {
                outSpan[onOut] = std::move(record);
            }
            ++onOut;
            ++status.n_published;
        };

        /*| contract: one pass over the undecided samples plus arriving, in slices small enough that the sink
                cannot overrun the output room.
        */
        const auto scan = [&](std::span<const T> arriving) -> std::expected<void, gr::Error> {
            _work.insert(_work.end(), arriving.begin(), arriving.end());
            if constexpr (kAligns) {
                /*| invariant: the kernel decides on _mags and interpolates on _work; both grow together, here only.
                 */
                const std::size_t known = _mags.size();
                _mags.resize(_work.size());
                for (std::size_t j = 0UZ; j < arriving.size(); ++j) {
                    _mags[known + j] = std::abs(arriving[j]);
                }
            }
            /*| frame: window is the span one position needs, guard included.
             */
            const std::size_t window = _scanner.phasedWindowSamples();
            std::size_t       base   = 0UZ;
            while (onOut < room && _work.size() - base >= window) {
                /*| why: a slice of window - 1 + k samples holds k decidable positions, so at most k frames;
                        with room for as many frames as samples, the slice is the whole buffer.
                */
                const std::size_t available = _work.size() - base;
                const std::size_t headroom  = room - onOut;
                const std::size_t slice     = headroom >= available ? available : std::min(available, window - 1UZ + headroom);
                _scanner.seek(_workStart + base);
                const std::expected<std::size_t, gr::Error> done = detail::consumed([&] {
                    if constexpr (kAligns) {
                        return _scanner.consume(std::span<const float>(_mags).subspan(base, slice), std::span<const T>(_work).subspan(base, slice), sink);
                    } else {
                        return _scanner.consume(std::span<const float>(_work).subspan(base, slice), sink);
                    }
                });
                if (!done) {
                    return std::unexpected(std::move(done.error()));
                }
                if (*done == 0UZ) {
                    break;
                }
                base += *done;
            }
            /*| why: the overrun drop takes the oldest samples; the newest are the ones still worth deciding.
             */
            const std::size_t capacity = window + kWorkReserve;
            if (_work.size() - base > capacity) {
                const std::size_t excess = _work.size() - base - capacity;
                status.n_overrun_dropped += excess;
                base += excess;
            }
            _work.erase(_work.begin(), _work.begin() + static_cast<std::ptrdiff_t>(base));
            if constexpr (kAligns) {
                _mags.erase(_mags.begin(), _mags.begin() + static_cast<std::ptrdiff_t>(base));
            }
            _workStart += base;
            prunePending(_workStart);
            return {};
        };
        /*| contract: a framing the kernel refuses on its re-check stops the block with ERROR and an error message;
                the records already built are published.
            verified-by: qa_PpmFramer "a framing the kernel refuses on its re-check stops the block with an error"
        */
        const auto fail = [&](gr::Error error) {
            this->emitErrorMessage("processBulk", std::move(error));
            std::ignore = inSpan.consume(inSpan.size());
            outSpan.publish(outConnected ? onOut : 0UZ);
            return work::Status::ERROR;
        };

        const std::span<const T> items(inSpan.begin(), inSpan.size());
        std::size_t              cut = 0UZ;
        for (const Arriving& tag : _arriving) {
            const auto entry = tag.map->find(property_map::key_type(detail::rateTagKey()));
            if (entry == tag.map->end()) {
                continue;
            }
            const float* value = entry->second.template get_if<float>();
            if (value == nullptr) {
                continue;
            }
            const std::size_t slot = slotsFor(*value);
            if (slot == 0UZ) {
                ++status.n_rate_refused;
                continue;
            }
            if (*value == _rate) {
                continue;
            }
            if (auto scanned = scan(items.subspan(cut, tag.at - cut)); !scanned) {
                return fail(std::move(scanned.error()));
            }
            cut = tag.at;
            /*| contract: a rate change splits the stream at the tag's sample. Held samples before it can be
                    decided under neither rate and go to n_tail_dropped.
            */
            _tailBanked += _work.size();
            _work.clear();
            _mags.clear();
            _workStart = inSpan.streamIndex + tag.at;
            _slot      = slot;
            _rate      = *value;
            _retired.candidates += _scanner.counters.candidates;
            _retired.nominations += _scanner.counters.nominations;
            _retired.admitted += _scanner.counters.admitted;
            _retired.crcFailed += _scanner.counters.crcFailed;
            _retired.shortFormat += _scanner.counters.shortFormat;
            arm(_scanner, settings);
            if (std::expected<void, gr::Error> prepared = _scanner.prepare(_framing, slot); !prepared) {
                return fail(std::move(prepared.error()));
            }
            prunePending(_workStart);
        }
        if (auto scanned = scan(items.subspan(cut)); !scanned) {
            return fail(std::move(scanned.error()));
        }

        status.n_samples += inSpan.size();
        status.n_candidates   = _retired.candidates + _scanner.counters.candidates;
        status.n_nominations  = _retired.nominations + _scanner.counters.nominations;
        status.n_admitted     = _retired.admitted + _scanner.counters.admitted;
        status.n_crc_failed   = _retired.crcFailed + _scanner.counters.crcFailed;
        status.n_short_format = _retired.shortFormat + _scanner.counters.shortFormat;
        /*| frame: the drop counts include what is still held, as if the stream ended here.
         */
        status.n_tail_dropped = _tailBanked + std::uint64_t{_work.size()};
        status.n_tags_dropped = _tagsBanked + static_cast<std::uint64_t>(std::ranges::count(_pending, false, &Pending::used));

        const std::size_t consumed = inSpan.size();
        std::ignore                = inSpan.consume(consumed);
        outSpan.publish(outConnected ? onOut : 0UZ);
        return consumed == 0UZ && onOut == 0UZ ? work::Status::INSUFFICIENT_INPUT_ITEMS : work::Status::OK;
    }

    /*| frame: start is the frame's first data sample (after the preamble); span is preamble plus data, the
            range whose tags the record carries.
    */
    [[nodiscard]] DataSet<std::uint8_t> buildRecord(const gr::digital::PpmFrame& frame) {
        const std::size_t preamble = _framing.preambleSlots * _slot;
        const std::size_t start    = frame.position + preamble;
        const std::size_t span     = preamble + 2UZ * frame.bits * _slot;

        DataSet<std::uint8_t> record;
        record.signal_values.assign(frame.octets.begin(), frame.octets.end());
        record.extents.push_back(static_cast<std::int32_t>(frame.octets.size()));
        record.signal_names.emplace_back("payload");
        record.signal_quantities.emplace_back("");
        record.signal_units.emplace_back("");
        record.meta_information.emplace_back();
        record.timing_events.emplace_back();
        record.timestamp = 0;

        property_map& meta = record.meta_information[0UZ];
        meta.insert_or_assign(property_map::key_type("trigger_name"), pmt::Value(std::string_view(settings.frame_label.value)));
        meta.insert_or_assign(property_map::key_type("protocol"), pmt::Value(std::string_view(settings.profile.value)));
        meta.insert_or_assign(property_map::key_type("sample_start"), pmt::Value(static_cast<std::uint64_t>(start)));
        meta.insert_or_assign(property_map::key_type("sequence"), pmt::Value(_sequence));
        meta.insert_or_assign(property_map::key_type("sample_rate"), pmt::Value(_rate));
        meta.insert_or_assign(property_map::key_type("mode_s_format"), pmt::Value(static_cast<gr::Size_t>(frame.format)));
        meta.insert_or_assign(property_map::key_type("crc_remainder"), pmt::Value(static_cast<gr::Size_t>(frame.remainder)));
        if (frame.outcome != gr::digital::PpmOutcome::ShortFormat) {
            /*| why: a short frame has no self-checking parity; a false crc_ok would read as a failure.
                verified-by: qa_PpmFramer "a short frame is counted, published only on request, and carries no crc_ok"
            */
            meta.insert_or_assign(property_map::key_type("crc_ok"), pmt::Value(frame.admitted()));
        }
        meta.insert_or_assign(property_map::key_type("preamble_strong"), pmt::Value(frame.strong));
        meta.insert_or_assign(property_map::key_type("preamble_weak"), pmt::Value(frame.weak));
        /*| frame: sample_phase in [-0.5, 0.5) samples. An admitted frame takes its window from the first position
                that passed, which can be the sample before the one its preamble sits nearest; this offset corrects
                it. Zero when no phase was searched (float, or phase_steps 1).
        */
        meta.insert_or_assign(property_map::key_type("sample_phase"), pmt::Value(frame.phase));

        auto& events = record.timing_events[0UZ];
        for (Pending& event : _pending) {
            if (event.at < frame.position || event.at >= frame.position + span) {
                continue;
            }
            event.used = true;
            /*| frame: a tag on a preamble sample gets a negative index, left unclamped.
             */
            events.emplace_back(static_cast<std::ptrdiff_t>(event.at) - static_cast<std::ptrdiff_t>(start), event.map);
        }

        ++_sequence;
        return record;
    }

    /*| contract: retires held tags before index before, which no later frame can carry; the unused ones count
            as dropped.
    */
    void prunePending(std::size_t before) {
        std::size_t retired = 0UZ;
        while (retired < _pending.size() && _pending[retired].at < before) {
            if (!_pending[retired].used) {
                ++_tagsBanked;
            }
            ++retired;
        }
        _pending.erase(_pending.begin(), _pending.begin() + static_cast<std::ptrdiff_t>(retired));
    }

    /*| contract: the samples a half-microsecond slot spans at rate, or zero when rate is not an even integer
            multiple of 1 MHz exactly as a float.
    */
    [[nodiscard]] static std::size_t slotsFor(float rate) noexcept {
        if (!(rate > 0.F)) {
            return 0UZ;
        }
        const auto slots = static_cast<std::size_t>(std::llround(static_cast<double>(rate) / 2.0e6));
        if (slots == 0UZ) {
            return 0UZ;
        }
        return static_cast<float>(2.0e6 * static_cast<double>(slots)) == rate ? slots : 0UZ;
    }
};

} // namespace adsb

#endif // GR4ADSB_ADSB_PPM_FRAMER_HPP
