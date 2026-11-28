#include "psf1_track_scan.h"
#include "psf2_provider_imported.h"

#include <atomic>
#include <initializer_list>
#include <stdlib.h>
#include <string.h>
#include <vector>
#include <algorithm>

namespace {
constexpr uint32_t ram_size = 0x200000u;
constexpr unsigned max_akao_sequences = 128u;
constexpr unsigned max_sony_sequences = 128u;
constexpr uint8_t sequence_tag_mask = 0x3fu;
constexpr uint8_t fixed_sequence_tag = 0x80u;
std::atomic<uint32_t> requested_tracks{0};
std::atomic<bool> requested_enabled{false};
const uint8_t *ram;
uint8_t *sequence_tags;
uint8_t *memory_tags;
Psf1TrackScanState state;
uint8_t register_tags[32];
uint8_t register_stream_bytes[32][4];
uint8_t pending_stream_bytes[4];
uint8_t pending_register;
uint8_t pending_tag;
uint8_t hi_tag;
uint8_t lo_tag;
uint8_t voice_pending[24];
int voice_gain[24];
uint32_t record_base[32];
uint64_t next_scan_sample;
unsigned initial_scan_attempts;
bool body_copy_scan_needed;
uint64_t next_body_copy_scan;
bool has_akao_body_copy;
uint32_t sony_sequence_end;
uint8_t last_sequence_tag;
unsigned sequence_age;
bool configured;
struct SonySequence {
    uint32_t start;
    uint32_t end;
    uint32_t used;
};
std::vector<SonySequence> sony_sequences;

struct SeqqMetaEvent {
    uint32_t end;
    uint32_t tempo;
    uint16_t numerator;
    uint16_t denominator;
    uint64_t tick;
};
struct SeqqEventPoint {
    uint32_t data;
    uint64_t tick;
};
struct SeqqCursorCandidate {
    uint32_t field;
    uint32_t value;
    unsigned changes;
};
struct SeqqMonitor {
    std::vector<SeqqMetaEvent> events;
    std::vector<uint32_t> loops;
    std::vector<SeqqEventPoint> points;
    Psf1AkaoPlaybackState music{};
    uint32_t header = 0;
    uint32_t start = 0;
    uint32_t end = 0;
    uint32_t used = 0;
    uint32_t division = 0;
    uint64_t meter_tick = 0;
    uint32_t cursor_field = 0;
    uint32_t last_cursor = 0;
    uint64_t next_scan = 0;
    unsigned scan_attempts = 0;
    unsigned candidate_count = 0;
    SeqqCursorCandidate candidates[8]{};
    bool valid = false;
} heartbeat;

uint16_t u16(uint32_t offset)
{
    return offset + 1u < ram_size ?
        (uint16_t)(ram[offset] | ((uint16_t)ram[offset + 1u] << 8)) : 0;
}

uint32_t u32(uint32_t offset)
{
    return (uint32_t)u16(offset) | ((uint32_t)u16(offset + 2u) << 16);
}

bool ram_offset(uint32_t address, uint32_t *offset)
{
    uint32_t physical = address & 0x1fffffffu;
    if (physical >= ram_size) return false;
    *offset = physical;
    return true;
}

unsigned popcount(uint32_t mask)
{
    unsigned result = 0;
    while (mask) { mask &= mask - 1u; ++result; }
    return result;
}

uint8_t pointer_tag(uint32_t value)
{
    uint32_t offset;
    return ram_offset(value, &offset) ? sequence_tags[offset] & sequence_tag_mask : 0;
}

uint8_t record_tag(uint32_t value)
{
    uint32_t offset;
    if (!ram_offset(value, &offset)) return 0;
    for (unsigned i = 0; i < 32u; ++i) {
        if (record_base[i] != 0u && offset == record_base[i]) return (uint8_t)(i + 1u);
    }
    return 0;
}

uint8_t record_context_tag(const uint32_t *registers)
{
    uint8_t tag = 0;
    for (unsigned i = 16u; i < 24u; ++i) {
        uint8_t current = record_tag(registers[i]);
        if (!current) continue;
        if (tag && tag != current) return 0;
        tag = current;
    }
    return tag;
}

struct AkaoHeader {
    uint32_t mask;
    uint32_t start[32];
    uint32_t end;
    uint32_t address;
    bool body_copy;
    uint8_t driver;
};
std::vector<AkaoHeader> akao_sequences;
uint32_t akao_record_sequence[32];
uint32_t akao_missed_pages[16];
unsigned akao_missed_count;
uint64_t akao_missed_retry_sample;

bool akao_header(uint32_t offset, unsigned header_size, AkaoHeader *out)
{
    uint32_t size = u16(offset + 6u);
    uint32_t mask = u32(offset + (header_size == 0x40u ? 0x20u : 0x10u));
    unsigned count = popcount(mask);
    uint32_t end = offset + size + (header_size == 0x40u ? 0u : 0x10u);
    unsigned table_count = count;
    if (header_size == 0x40u && mask) {
        table_count = 32u;
        while (!(mask & (1u << (table_count - 1u)))) --table_count;
    }
    uint32_t table_end = offset + header_size + table_count * 2u;
    if (!count || (header_size != 0x40u && (mask & 0xff000000u)) ||
        size < header_size || end > ram_size || table_end >= end) return false;
    if (header_size == 0x40u &&
        (u32(offset + 0x28u) || u32(offset + 0x2cu) ||
         u32(offset + 0x38u) || u32(offset + 0x3cu))) return false;
    memset(out, 0, sizeof(*out));
    unsigned index = 0;
    for (unsigned track = 0; track < 32u; ++track) {
        if (!(mask & (1u << track))) continue;
        uint32_t field = offset + header_size +
            (header_size == 0x40u ? track : index++) * 2u;
        uint32_t start = field + u16(field) + (header_size == 0x40u ? 0u : 2u);
        if (start < table_end || start >= end) return false;
        for (unsigned j = 0; j < track; ++j) {
            if (out->start[j] == start) return false;
        }
        out->start[track] = start;
    }
    if (header_size == 0x40u) {
        for (uint32_t field : {0x30u, 0x34u}) {
            uint32_t relative = u32(offset + field);
            uint32_t section = offset + field + relative;
            if (relative && section >= table_end && section < end) {
                bool after_tracks = true;
                for (uint32_t start : out->start) {
                    if (start && section <= start) after_tracks = false;
                }
                if (after_tracks) end = section;
            }
        }
    }
    out->mask = mask;
    for (unsigned track = 0; track < 32u; ++track) {
        if (out->start[track] && ram[out->start[track]] == 0xa0u)
            out->mask &= ~(1u << track);
    }
    out->end = end;
    out->address = offset;
    out->driver = header_size == 0x40u ? PSF1_MUSIC_DRIVER_AKAO_LATE :
        PSF1_MUSIC_DRIVER_AKAO_EARLY;
    return out->mask != 0u;
}

void tag_akao_sequence(const AkaoHeader &sequence)
{
    for (unsigned track = 0; track < 32u; ++track) {
        uint32_t start = sequence.start[track];
        uint32_t end = sequence.end;
        if (!start || !(sequence.mask & (1u << track))) continue;
        for (uint32_t other : sequence.start) {
            if (other > start && other < end) end = other;
        }
        memset(sequence_tags + start, ((int)track + 1) | fixed_sequence_tag, end - start);
    }
}

void use_akao_sequence(const AkaoHeader &sequence)
{
    state.used_tracks = sequence.mask;
    state.sequence_address = sequence.address;
    state.driver_type = sequence.driver;
    state.detected = 1u;
}

void find_akao_body_copies()
{
    unsigned sources = (unsigned)akao_sequences.size();
    for (unsigned i = 0; i < sources && akao_sequences.size() < max_akao_sequences; ++i) {
        AkaoHeader source = akao_sequences[i];
        if (source.body_copy) continue;
        uint32_t start = source.address + 0x10u;
        uint32_t count = source.end - start;
        if (count < 32u) continue;
        uint32_t position = 0;
        while (position <= ram_size - count && akao_sequences.size() < max_akao_sequences) {
            const uint8_t *found = (const uint8_t *)memchr(ram + position, ram[start],
                ram_size - count - position + 1u);
            if (!found) break;
            uint32_t copy_start = (uint32_t)(found - ram);
            position = copy_start + 1u;
            if (copy_start == start || copy_start < 0x10u ||
                memcmp(found, ram + start, 32u) ||
                memcmp(found + 32u, ram + start + 32u, count - 32u)) continue;
            uint32_t copy_base = copy_start - 0x10u;
            bool known = false;
            for (const AkaoHeader &sequence : akao_sequences)
                if (sequence.address == copy_base) { known = true; break; }
            if (known) continue;
            AkaoHeader copy = source;
            copy.address = copy_base;
            copy.end = copy_start + count;
            copy.body_copy = true;
            for (uint32_t &track : copy.start)
                if (track) track = copy_start + (track - start);
            akao_sequences.push_back(copy);
            tag_akao_sequence(copy);
            has_akao_body_copy = true;
        }
    }
}

bool scan_akao()
{
    if (!akao_sequences.empty()) return true;
    for (uint32_t offset = 0; offset + 0x80u < ram_size &&
         akao_sequences.size() < max_akao_sequences; ++offset) {
        if (memcmp(ram + offset, "AKAO", 4u) != 0) continue;
        for (unsigned header_size : {0x40u, 0x20u, 0x14u}) {
            AkaoHeader candidate;
            if (!akao_header(offset, header_size, &candidate)) continue;
            akao_sequences.push_back(candidate);
            tag_akao_sequence(candidate);
            break;
        }
    }
    if (akao_sequences.empty()) return false;
    find_akao_body_copies();
    state.driver_type = akao_sequences[0].driver;
    if (akao_sequences.size() == 1u) use_akao_sequence(akao_sequences[0]);
    return true;
}

uint32_t akao_sequence_at(uint32_t address)
{
    uint32_t offset;
    if (!ram_offset(address, &offset)) return 0;
    for (const AkaoHeader &sequence : akao_sequences) {
        if (offset >= sequence.address && offset < sequence.end) return sequence.address;
    }
    uint32_t page = (offset >> 12) + 1u;
    if (akao_sequences.size() >= max_akao_sequences) return 0;
    for (unsigned i = 0; i < akao_missed_count; ++i) if (akao_missed_pages[i] == page) return 0;
    /* Some players relocate a sequence from a bank after boot. Resolve that
       copy only when its tagged cursor is actually read, not by song identity. */
    uint32_t lower = offset > 0x10010u ? offset - 0x10010u : 0u;
    for (uint32_t at = offset; at > lower; --at) {
        if (at + 0x80u >= ram_size || memcmp(ram + at, "AKAO", 4u) != 0) continue;
        for (unsigned size : {0x40u, 0x20u, 0x14u}) {
            AkaoHeader candidate;
            if (!akao_header(at, size, &candidate) || offset >= candidate.end) continue;
            akao_sequences.push_back(candidate);
            tag_akao_sequence(candidate);
            return candidate.address;
        }
    }
    if (akao_missed_count < 16u) akao_missed_pages[akao_missed_count++] = page;
    return 0;
}

bool variable_length(uint32_t *cursor, uint32_t limit, uint32_t *value)
{
    *value = 0;
    for (unsigned i = 0; i < 4u && *cursor < limit; ++i) {
        uint8_t byte = ram[(*cursor)++];
        *value = (*value << 7) | (byte & 0x7fu);
        if (!(byte & 0x80u)) return true;
    }
    return false;
}

bool midi_events(uint32_t start, uint32_t limit, uint8_t driver, bool commit,
                 uint32_t *out_used = nullptr,
                 std::vector<SeqqMetaEvent> *meta_events = nullptr,
                 std::vector<uint32_t> *loop_starts = nullptr,
                 std::vector<SeqqEventPoint> *points = nullptr,
                 uint32_t *out_end = nullptr, bool tag_stream = false, bool allow_empty = false)
{
    if (start >= limit || limit > ram_size) return false;
    bool seqq = driver == PSF1_MUSIC_DRIVER_HEARTBEAT_SEQQ;
    uint32_t cursor = start;
    uint32_t used = 0;
    uint32_t open_loops = 0;
    bool closed_loop = false;
    uint8_t running = 0;
    uint64_t ticks = 0;
    auto finish = [&]() {
        if (!used && !allow_empty) return false;
        if (out_used) *out_used = used;
        if (out_end) *out_end = cursor;
        if (commit) {
            state.used_tracks = used;
            state.sequence_address = start;
            state.driver_type = driver;
            state.detected = 1u;
        }
        return true;
    };
    for (unsigned event = 0; event < 65536u && cursor < limit; ++event) {
        if (seqq && limit - cursor >= 3u && ram[cursor] == 0xffu &&
            ram[cursor + 1u] == 0x2fu && ram[cursor + 2u] == 0u) {
            if (points) points->push_back({cursor, ticks});
            return finish();
        }
        /* Some PSF rips omit FF 2F after a completed NRPN loop. Do not
           interpret its zero-filled tail or the next RAM bank as notes. */
        if (!seqq && closed_loop && !open_loops && used && limit - cursor >= 12u) {
            bool padding = true;
            for (unsigned i = 0; i < 12u; ++i) {
                if (ram[cursor + i]) { padding = false; break; }
            }
            if (padding) return finish();
        }
        uint32_t delta;
        if (!variable_length(&cursor, limit, &delta) || cursor >= limit) return false;
        ticks += delta;
        uint32_t event_start = cursor;
        if (points) points->push_back({event_start, ticks});
        uint8_t status = ram[cursor];
        if (status & 0x80u) { ++cursor; running = status; }
        else status = running;
        if (status >= 0x80u && status <= 0xefu) {
            running = status;
            unsigned bytes = (status & 0xe0u) == 0xc0u ? 1u : 2u;
            if (cursor + bytes > limit) return false;
            for (unsigned i = 0; i < bytes; ++i) if (ram[cursor + i] & 0x80u) return false;
            if ((status & 0xf0u) == 0x90u && ram[cursor + 1u] != 0u) {
                used |= 1u << (status & 15u);
            }
            if ((status & 0xf0u) == 0xb0u && ram[cursor] == 99u) {
                uint32_t bit = 1u << (status & 15u);
                if (ram[cursor + 1u] == 20u) {
                    open_loops |= bit;
                    if (loop_starts) loop_starts->push_back(cursor + bytes);
                }
                else if (ram[cursor + 1u] == 30u && (open_loops & bit)) {
                    open_loops &= ~bit;
                    closed_loop = true;
                }
            }
            cursor += bytes;
            if (commit || tag_stream)
                memset(sequence_tags + event_start, (status & 15u) + 1u, cursor - event_start);
        } else if (status == 0xffu) {
            if (cursor >= limit) return false;
            uint8_t meta = ram[cursor++];
            if (seqq) {
                uint32_t length;
                if (!variable_length(&cursor, limit, &length) || length > limit - cursor) return false;
                if (meta == 0x2fu) return length == 0u && finish();
                if ((meta == 0x51u && length != 3u) || (meta == 0x58u && length != 4u)) return false;
                if (meta == 0x58u && (!ram[cursor] || ram[cursor] > 32u || ram[cursor + 1u] > 7u)) return false;
                if (meta_events && (meta == 0x51u || meta == 0x58u)) {
                    SeqqMetaEvent change{};
                    change.end = cursor + length;
                    change.tick = ticks;
                    if (meta == 0x51u) change.tempo = ((uint32_t)ram[cursor] << 16) |
                        ((uint32_t)ram[cursor + 1u] << 8) | ram[cursor + 2u];
                    else {
                        change.numerator = ram[cursor];
                        change.denominator = (uint16_t)(1u << ram[cursor + 1u]);
                    }
                    meta_events->push_back(change);
                }
                cursor += length;
                continue;
            }
            if (meta == 0x2fu) return finish();
            /* Sony SEQ tempo events have three payload bytes, without the
               SMF length byte. FF running status also covers repeated tempos. */
            if (meta != 0x51u || limit - cursor < 3u) return false;
            cursor += 3u;
        } else if (status == 0xf0u || status == 0xf7u) {
            uint32_t length;
            if (!variable_length(&cursor, limit, &length) || length > limit - cursor) return false;
            cursor += length;
        } else return false;
    }
    return false;
}

bool sony_events(uint32_t start, bool commit, uint32_t *out_end = nullptr)
{
    uint32_t limit = start + 0x40000u < ram_size ? start + 0x40000u : ram_size;
    return midi_events(start, limit, PSF1_MUSIC_DRIVER_SONY_SEQ, commit,
        nullptr, nullptr, nullptr, nullptr, out_end);
}

bool scan_heartbeat(bool commit)
{
    if (heartbeat.valid) return !commit ||
        midi_events(heartbeat.start, heartbeat.end, PSF1_MUSIC_DRIVER_HEARTBEAT_SEQQ, true);
    for (uint32_t offset = 0; offset + 19u < ram_size; ++offset) {
        if (memcmp(ram + offset, "qQES", 4u) != 0 || u16(offset + 4u) != 0u) continue;
        unsigned division = ((unsigned)ram[offset + 8u] << 8) | ram[offset + 9u];
        unsigned tempo = ((unsigned)ram[offset + 10u] << 16) |
            ((unsigned)ram[offset + 11u] << 8) | ram[offset + 12u];
        unsigned channels = ram[offset + 15u];
        if (!division || division > 0x7fffu || !tempo ||
            !ram[offset + 13u] || ram[offset + 13u] > 32u || ram[offset + 14u] > 7u ||
            !channels || channels > 16u) continue;
        uint32_t limit = offset + 0x40000u < ram_size ? offset + 0x40000u : ram_size;
        if (offset >= 0x3cu) {
            uint32_t container = offset - 0x3cu;
            uint32_t size = u32(container);
            bool adjacent = ram[container + 6u] <= 4u;
            for (unsigned bank = 0; bank < 4u; ++bank) {
                if (u32(container + 0x0cu + bank * 12u) ||
                    u32(container + 0x10u + bank * 12u)) adjacent = false;
            }
            if (adjacent && size >= 19u && size <= ram_size - offset) limit = offset + size;
        }
        uint32_t used = 0;
        std::vector<SeqqMetaEvent> events;
        std::vector<uint32_t> loops;
        std::vector<SeqqEventPoint> points;
        if (!midi_events(offset + 16u, limit, PSF1_MUSIC_DRIVER_HEARTBEAT_SEQQ,
                false, &used, &events, &loops, &points)) continue;
        if (popcount(used) > channels) continue;
        heartbeat.header = offset;
        heartbeat.start = heartbeat.last_cursor = offset + 16u;
        heartbeat.end = limit;
        heartbeat.used = used;
        heartbeat.division = division;
        heartbeat.events.swap(events);
        heartbeat.loops.swap(loops);
        heartbeat.points.swap(points);
        heartbeat.music.tempo = tempo;
        heartbeat.music.beats_per_measure = ram[offset + 13u];
        heartbeat.music.beat_denominator = (uint16_t)(1u << ram[offset + 14u]);
        heartbeat.music.driver_type = PSF1_MUSIC_DRIVER_HEARTBEAT_SEQQ;
        heartbeat.music.detected = 1;
        heartbeat.valid = true;
        return !commit || midi_events(offset + 16u, limit, PSF1_MUSIC_DRIVER_HEARTBEAT_SEQQ, true);
    }
    return false;
}

void observe_seqq_cursor(uint32_t opcode, const uint32_t *r)
{
    if ((opcode >> 26) != 0x23u) return;
    unsigned rs = (opcode >> 21) & 31u;
    uint32_t field;
    if (rs == 29u || !ram_offset(r[rs] + (int16_t)opcode, &field) ||
        field + 4u > ram_size || (field >= heartbeat.header && field < heartbeat.end)) return;
    uint32_t value;
    if (!ram_offset(u32(field), &value) || value < heartbeat.start || value >= heartbeat.end) return;
    unsigned index = 0;
    while (index < heartbeat.candidate_count && heartbeat.candidates[index].field != field) ++index;
    if (index == heartbeat.candidate_count) {
        if (value > heartbeat.start + 128u || index >= 8u) return;
        heartbeat.candidates[index] = {field, value, 0};
        ++heartbeat.candidate_count;
    }
    SeqqCursorCandidate &candidate = heartbeat.candidates[index];
    if (value > candidate.value && value - candidate.value <= 32u) ++candidate.changes;
    else if (value < candidate.value || value - candidate.value > 32u) candidate.changes = 0;
    candidate.value = value;
    if (candidate.changes >= 4u) {
        heartbeat.cursor_field = field;
        psf1_seqq_observer_active = 0;
    }
}

void update_seqq_music()
{
    if (!heartbeat.valid || !heartbeat.cursor_field) return;
    uint32_t cursor;
    if (!ram_offset(u32(heartbeat.cursor_field), &cursor) ||
        cursor < heartbeat.start || cursor > heartbeat.end) return;
    auto apply = [](uint32_t first, uint32_t last) {
        for (const SeqqMetaEvent &event : heartbeat.events) {
            if (event.end <= first || event.end > last) continue;
            if (event.tempo) heartbeat.music.tempo = event.tempo;
            if (event.numerator) {
                heartbeat.music.beats_per_measure = event.numerator;
                heartbeat.music.beat_denominator = event.denominator;
                heartbeat.meter_tick = event.tick;
            }
        }
    };
    if (cursor != heartbeat.last_cursor) {
        if (cursor < heartbeat.last_cursor) {
            apply(heartbeat.last_cursor, heartbeat.end);
            uint32_t loop = heartbeat.start;
            for (uint32_t start : heartbeat.loops) if (start <= cursor && start > loop) loop = start;
            heartbeat.last_cursor = loop;
        }
        apply(heartbeat.last_cursor, cursor);
        heartbeat.last_cursor = cursor;
    }
    /* The sequencer keeps its next-event delay in 24.8 microseconds next
       to the discovered cursor. Validate that layout instead of using PC time. */
    uint32_t field = heartbeat.cursor_field;
    if (field < 8u || field + 16u > ram_size || !heartbeat.division ||
        u32(field + 12u) != heartbeat.division || heartbeat.points.empty()) return;
    uint32_t unit = u32(field + 8u);
    uint64_t expected = ((uint64_t)heartbeat.music.tempo * 256u) / heartbeat.division;
    if (!unit || expected > UINT32_MAX || unit + 1ull < expected || unit > expected + 1u) return;
    auto point = std::upper_bound(heartbeat.points.begin(), heartbeat.points.end(), cursor,
        [](uint32_t value, const SeqqEventPoint &item) { return value < item.data; });
    if (point == heartbeat.points.begin()) return;
    --point;
    int32_t delay = (int32_t)u32(field - 8u);
    uint64_t remaining = delay > 0 ? ((uint64_t)delay + unit - 1u) / unit : 0u;
    uint64_t tick = point->tick > remaining ? point->tick - remaining : 0u;
    uint64_t origin = heartbeat.meter_tick <= tick ? heartbeat.meter_tick : 0u;
    unsigned denominator = heartbeat.music.beat_denominator;
    unsigned per_beat = denominator ? (heartbeat.division * 4u) / denominator : 0u;
    unsigned numerator = heartbeat.music.beats_per_measure;
    if (!per_beat || per_beat > 0xffffu || !numerator) return;
    uint64_t beat = (tick - origin) / per_beat;
    heartbeat.music.ticks_per_beat = (uint16_t)per_beat;
    heartbeat.music.current_tick = (uint16_t)((tick - origin) % per_beat);
    heartbeat.music.current_beat = (uint16_t)(beat % numerator);
}

bool add_sony_sequence(uint32_t timing, uint32_t start, uint32_t limit)
{
    if (sony_sequences.size() >= max_sony_sequences || start >= limit ||
        limit > ram_size || timing + 7u > start) return false;
    unsigned division = ((unsigned)ram[timing] << 8) | ram[timing + 1u];
    unsigned tempo = ((unsigned)ram[timing + 2u] << 16) |
        ((unsigned)ram[timing + 3u] << 8) | ram[timing + 4u];
    uint32_t end = 0, used = 0;
    if (!division || division > 0x7fffu || tempo < 10000u || tempo > 10000000u ||
        !ram[timing + 5u] || ram[timing + 5u] > 32u || ram[timing + 6u] > 7u ||
        !midi_events(start, limit, PSF1_MUSIC_DRIVER_SONY_SEQ, false,
            &used, nullptr, nullptr, nullptr, &end, false, true)) return false;
    if (!used) return true;
    sony_sequences.push_back({start, end, used});
    /* Preserve provenance from the first note while waiting for the native
       player to identify which loaded sequence is active. */
    midi_events(start, limit, PSF1_MUSIC_DRIVER_SONY_SEQ, false,
        nullptr, nullptr, nullptr, nullptr, nullptr, true);
    return true;
}

bool scan_sony(uint32_t raw_sequence)
{
    if (sony_sequences.empty()) {
        for (uint32_t offset = 0; offset + 15u < ram_size &&
             sony_sequences.size() < max_sony_sequences; ++offset) {
            if (memcmp(ram + offset, "pQES", 4u) != 0) continue;
            uint32_t version = u32(offset + 4u);
            if (version == 0x01000000u && add_sony_sequence(offset + 8u, offset + 15u,
                    std::min(offset + 15u + 0x40000u, ram_size))) continue;
            if (u16(offset + 4u) != 0u) continue;
            /* SEP banks share the pQES signature. Their two-byte version is
               followed by numbered entries, each with its own timing and
               big-endian data length. Tag every entry before playback. */
            uint32_t entry = offset + 6u;
            unsigned entries = 0;
            while (entry + 13u <= ram_size && entries++ < max_sony_sequences &&
                   sony_sequences.size() < max_sony_sequences) {
                if (u16(entry) == 0xffffu) break;
                uint32_t start = entry + 13u;
                uint32_t bytes = ((uint32_t)ram[entry + 9u] << 24) |
                    ((uint32_t)ram[entry + 10u] << 16) |
                    ((uint32_t)ram[entry + 11u] << 8) | ram[entry + 12u];
                if (bytes < 3u || bytes > std::min(0x40000u, ram_size - start) ||
                    !add_sony_sequence(entry + 2u, start, start + bytes)) break;
                entry = start + bytes;
            }
        }
    }
    const SonySequence *selected = nullptr;
    for (const SonySequence &sequence : sony_sequences) {
        /* A bank can contain unused sequences with identical headers. */
        if (raw_sequence >= sequence.start && raw_sequence < sequence.end &&
            (!selected || sequence.start > selected->start)) selected = &sequence;
    }
    if (!selected && !raw_sequence && sony_sequences.size() == 1u) selected = &sony_sequences[0];
    if (selected) {
        state.used_tracks = selected->used;
        state.sequence_address = selected->start;
        state.driver_type = PSF1_MUSIC_DRIVER_SONY_SEQ;
        state.detected = 1u;
        sony_sequence_end = selected->end;
        return true;
    }
    if (raw_sequence && raw_sequence < ram_size) {
        for (uint32_t start : {raw_sequence - 1u, raw_sequence}) {
            if (sony_events(start, false) && sony_events(start, true, &sony_sequence_end)) return true;
        }
    }
    return false;
}

uint8_t merge(uint8_t first, uint8_t second)
{
    return !first ? second : !second || first == second ? first : 0;
}

bool selected_track(uint8_t tag, uint32_t selection)
{
    return !selection || (state.used_tracks &&
        (selection & state.used_tracks) == state.used_tracks) ||
        (tag && (selection & (1u << (tag - 1u))));
}

uint8_t load_tag(uint32_t address, unsigned width, uint8_t base_tag,
                 unsigned base_register, uint32_t base_value, int16_t displacement)
{
    uint32_t offset;
    if (!ram_offset(address, &offset) || width > ram_size - offset) return 0;
    uint8_t tag = sequence_tags[offset] & sequence_tag_mask;
    if (tag) {
        last_sequence_tag = tag;
        sequence_age = 0;
        return tag;
    }
    if (width == 4u) {
        uint32_t value = u32(offset);
        bool akao = state.driver_type == PSF1_MUSIC_DRIVER_AKAO_EARLY ||
            state.driver_type == PSF1_MUSIC_DRIVER_AKAO_LATE;
        bool late_akao = state.driver_type == PSF1_MUSIC_DRIVER_AKAO_LATE;
        /* SPU sample addresses and pitches are not CPU pointers. Their low
           numeric values can overlap an unused sequence in main RAM. */
        tag = !late_akao || (value & 0xe0000000u) == (base_value & 0xe0000000u) ?
            pointer_tag(value) : 0;
        if (tag) {
            uint32_t base;
            if (akao && base_register != 29u &&
                displacement >= 0 && displacement < 0x400 && ram_offset(base_value, &base) &&
                !sequence_tags[base] && base != 0u) {
                uint32_t image = akao_sequence_at(value);
                bool copy_image = false;
                for (const AkaoHeader &sequence : akao_sequences)
                    if (sequence.address == image) { copy_image = sequence.body_copy; break; }
                /* In a headerless instance the base cursor is authoritative;
                   secondary pointers may refer to shared instrument data. */
                if ((image || !late_akao) && (!copy_image || displacement == 0)) {
                    uint32_t previous = record_base[tag - 1u];
                    bool strict = late_akao || copy_image;
                    if (!strict || !previous || base < previous || base - previous >= 0x400u)
                        record_base[tag - 1u] = base;
                    for (unsigned i = 0; strict && i < 32u; ++i) {
                        if (i != tag - 1u && record_base[i] == record_base[tag - 1u]) {
                            record_base[i] = 0;
                            akao_record_sequence[i] = 0;
                        }
                    }
                    register_tags[base_register] = tag;
                    akao_record_sequence[tag - 1u] = image;
                }
            }
            return tag;
        }
    }
    tag = memory_tags[offset];
    for (unsigned i = 1; i < width; ++i) tag = merge(tag, memory_tags[offset + i]);
    return tag ? tag : base_tag;
}

void store_tag(uint32_t address, uint32_t value, unsigned width, uint8_t tag)
{
    uint32_t offset;
    if (ram_offset(address, &offset) && width <= ram_size - offset) {
        memset(memory_tags + offset, tag, width);
        return;
    }
    uint32_t physical = address & 0x1fffffffu;
    if (physical < 0x1f801c00u || physical >= 0x1f801d80u) return;
    unsigned voice = (physical - 0x1f801c00u) / 16u;
    unsigned field = physical & 15u;
    if (field == 6u || (field == 4u && tag)) {
        if (!tag && sequence_age < 2048u) tag = last_sequence_tag;
        if (tag) {
            voice_pending[voice] = tag;
            if (!state.voice_tracks[voice]) state.voice_tracks[voice] = tag;
        }
    }
    (void)value;
}

void clear_track_scan()
{
    psf1_track_scan_active = 0;
    psf1_track_scan_filter_active = 0;
    free(sequence_tags);
    free(memory_tags);
    sequence_tags = memory_tags = nullptr;
    memset(&state, 0, sizeof(state));
    memset(register_tags, 0, sizeof(register_tags));
    memset(register_stream_bytes, 0, sizeof(register_stream_bytes));
    memset(pending_stream_bytes, 0, sizeof(pending_stream_bytes));
    memset(voice_pending, 0, sizeof(voice_pending));
    memset(record_base, 0, sizeof(record_base));
    int initial_gain = requested_enabled.load(std::memory_order_acquire) &&
        requested_tracks.load(std::memory_order_relaxed) ? 0 : 4096;
    for (int &gain : voice_gain) gain = initial_gain;
    pending_register = pending_tag = hi_tag = lo_tag = last_sequence_tag = 0;
    sequence_age = 4096u;
    next_scan_sample = 0;
    initial_scan_attempts = 0;
    body_copy_scan_needed = false;
    next_body_copy_scan = 0;
    has_akao_body_copy = false;
    sony_sequence_end = 0;
    sony_sequences.clear();
    akao_sequences.clear();
    memset(akao_record_sequence, 0, sizeof(akao_record_sequence));
    akao_missed_count = 0;
    akao_missed_retry_sample = 0;
    configured = false;
}
}

extern "C" {
int psf1_track_scan_active;
int psf1_track_scan_filter_active;
int psf1_seqq_observer_active;

void psf1_track_scan_configure(int enabled, uint32_t selected_tracks)
{
    requested_tracks.store(selected_tracks, std::memory_order_relaxed);
    requested_enabled.store(enabled != 0, std::memory_order_release);
}

void psf1_track_scan_reset(const uint8_t *new_ram)
{
    clear_track_scan();
    ram = new_ram;
    heartbeat = SeqqMonitor{};
    psf1_seqq_observer_active = 0;
}

void psf1_track_scan_poll(uint64_t sample_pos, uint32_t sony_sequence_address)
{
    if (sample_pos >= akao_missed_retry_sample) {
        akao_missed_count = 0;
        akao_missed_retry_sample = sample_pos + 11025u;
    }
    if (ram && !heartbeat.valid && heartbeat.scan_attempts < 8u && sample_pos >= heartbeat.next_scan) {
        ++heartbeat.scan_attempts;
        heartbeat.next_scan = sample_pos + 11025u;
        scan_heartbeat(false);
    }
    psf1_seqq_observer_active = heartbeat.valid && !heartbeat.cursor_field && sample_pos < 441000u;
    update_seqq_music();
    bool enabled = ram != nullptr && requested_enabled.load(std::memory_order_acquire);
    state.selected_tracks = enabled ? requested_tracks.load(std::memory_order_relaxed) : 0u;
    bool sony_changed = state.detected && state.driver_type == PSF1_MUSIC_DRIVER_SONY_SEQ &&
        sony_sequence_address && (sony_sequence_address < state.sequence_address ||
        sony_sequence_address >= sony_sequence_end);
    if (enabled != configured || sony_changed) {
        clear_track_scan();
        configured = enabled;
        if (enabled) {
            sequence_tags = (uint8_t *)calloc(ram_size, 1);
            memory_tags = (uint8_t *)calloc(ram_size, 1);
        }
    }
    psf1_track_scan_active = enabled &&
        (state.detected || !sony_sequences.empty() || !akao_sequences.empty());
    psf1_track_scan_filter_active = enabled;
    if (enabled && body_copy_scan_needed && sample_pos >= next_body_copy_scan) {
        body_copy_scan_needed = false;
        next_body_copy_scan = sample_pos + 11025u;
        find_akao_body_copies();
    }
    if (!enabled || !sequence_tags || !memory_tags ||
        state.detected || sample_pos < next_scan_sample) return;
    next_scan_sample = sample_pos + (initial_scan_attempts++ < 8u ? 735u : 11025u);
    if (scan_akao() || scan_sony(sony_sequence_address) || scan_heartbeat(true) ||
        !sony_sequences.empty()) psf1_track_scan_active = 1;
    if (!akao_sequences.empty() && !has_akao_body_copy && next_body_copy_scan == 0u) {
        body_copy_scan_needed = true;
        next_body_copy_scan = sample_pos + 11025u;
    }
}

int psf1_seqq_get_music_state(Psf1AkaoPlaybackState *out_state)
{
    if (!out_state || !heartbeat.valid) return 0;
    update_seqq_music();
    *out_state = heartbeat.music;
    return 1;
}

void psf1_track_scan_get_state(Psf1TrackScanState *out_state)
{
    if (!out_state) return;
    *out_state = state;
    out_state->muted_voices = 0;
    uint32_t selection = requested_tracks.load(std::memory_order_relaxed);
    out_state->selected_tracks = selection;
    if (!psf1_track_scan_filter_active || !selection) return;
    for (unsigned voice = 0; voice < 24u; ++voice) {
        uint8_t tag = state.voice_tracks[voice];
        if (!selected_track(tag, selection)) out_state->muted_voices |= 1u << voice;
    }
}

void psf1_track_scan_instruction(uint32_t opcode, const uint32_t *r, uint32_t delay_register)
{
    if (psf1_seqq_observer_active) observe_seqq_cursor(opcode, r);
    if (!psf1_track_scan_active) return;
    /* Follow sequence provenance through the driver's RAM buffers, without
       changing emulated registers, note allocation, or sequence timing. */
    unsigned op = opcode >> 26;
    unsigned rs = (opcode >> 21) & 31u, rt = (opcode >> 16) & 31u, rd = (opcode >> 11) & 31u;
    uint8_t a = register_tags[rs], b = register_tags[rt];
    uint8_t result = 0;
    uint8_t stream_bytes[4] = {};
    int destination = -1;
    bool load = false;
    if (sequence_age < 4096u) ++sequence_age;
    if (op >= 0x20u && op <= 0x2eu) {
        uint32_t address = r[rs] + (int16_t)opcode;
        uint8_t base = record_tag(r[rs]);
        if (!base) base = a;
        if (op <= 0x26u) {
            unsigned width = op == 0x20u || op == 0x24u ? 1u : op == 0x21u || op == 0x25u ? 2u : 4u;
            result = load_tag(address & ~(width == 4u ? 3u : 0u), width, base, rs, r[rs], (int16_t)opcode);
            uint32_t offset;
            if (ram_offset(address, &offset) && width <= ram_size - offset)
                for (unsigned i = 0; i < width; ++i)
                    stream_bytes[i] = sequence_tags[offset + i] & sequence_tag_mask;
            destination = (int)rt;
            load = true;
        } else if (op == 0x28u || op == 0x29u || op == 0x2bu || op == 0x2au || op == 0x2eu) {
            unsigned width = op == 0x28u ? 1u : op == 0x29u ? 2u : 4u;
            uint8_t record = record_tag(r[rs]);
            uint32_t physical = address & 0x1fffffffu;
            if (state.driver_type == PSF1_MUSIC_DRIVER_AKAO_LATE &&
                physical >= 0x1f801c00u && physical < 0x1f801d80u &&
                ((physical & 15u) == 4u || (physical & 15u) == 6u)) {
                uint8_t context = record_context_tag(r);
                if (context) record = context;
            }
            store_tag(address, r[rt], width, record ? record : b ? b : base);
            uint32_t offset;
            if (ram_offset(address, &offset) && width <= ram_size - offset) {
                for (unsigned i = 0; i < width; ++i) {
                    uint32_t byte = offset + i;
                    /* Decoding into a verified AKAO stream must not erase its
                       track layout with the untagged compressed source. */
                    if (!(sequence_tags[byte] & fixed_sequence_tag))
                        sequence_tags[byte] = register_stream_bytes[rt][i];
                }
            }
        }
    } else if (op == 0u) {
        unsigned fn = opcode & 63u;
        if (fn <= 7u && fn != 1u && fn != 5u) { destination = (int)rd; result = merge(a, b); }
        else if (fn == 9u) destination = (int)rd;
        else if (fn == 0x10u || fn == 0x12u) { destination = (int)rd; result = fn == 0x10u ? hi_tag : lo_tag; }
        else if (fn == 0x11u) hi_tag = a;
        else if (fn == 0x13u) lo_tag = a;
        else if (fn >= 0x18u && fn <= 0x1bu) hi_tag = lo_tag = merge(a, b);
        else if (fn >= 0x20u && fn <= 0x2bu) { destination = (int)rd; result = rs == rt && (fn == 0x23u || fn == 0x26u) ? 0 : merge(a, b); }
        if ((fn == 0x21u || fn == 0x25u) && (rs == 0u || rt == 0u))
            memcpy(stream_bytes, register_stream_bytes[rs == 0u ? rt : rs], 4u);
    } else if (op >= 8u && op <= 15u) {
        destination = (int)rt;
        result = op == 15u ? 0 : a;
    } else if (op == 3u || (op == 1u && (rt == 16u || rt == 17u))) destination = 31;
    else if (op >= 0x10u && op <= 0x12u && (rs == 0u || rs == 2u)) { destination = (int)rt; load = true; }
    if (pending_register) {
        register_tags[pending_register] = pending_tag;
        memcpy(register_stream_bytes[pending_register], pending_stream_bytes, 4u);
    }
    pending_register = pending_tag = 0;
    if (destination > 0) {
        if (load && delay_register == 32u) {
            pending_register = (uint8_t)destination;
            pending_tag = result;
            memcpy(pending_stream_bytes, stream_bytes, 4u);
        } else {
            register_tags[destination] = result;
            memcpy(register_stream_bytes[destination], stream_bytes, 4u);
        }
    }
    register_tags[0] = 0;
}

void psf1_track_scan_key_on(unsigned voice)
{
    if (!psf1_track_scan_active || voice >= 24u) return;
    state.voice_tracks[voice] = voice_pending[voice];
    uint32_t selection = requested_tracks.load(std::memory_order_relaxed);
    uint8_t tag = state.voice_tracks[voice];
    if (!tag && !akao_sequences.empty()) body_copy_scan_needed = true;
    if (tag && akao_record_sequence[tag - 1u]) {
        for (const AkaoHeader &sequence : akao_sequences) {
            if (sequence.address == akao_record_sequence[tag - 1u] &&
                (sequence.mask & (1u << (tag - 1u)))) {
                use_akao_sequence(sequence);
                break;
            }
        }
    }
    voice_gain[voice] = selected_track(tag, selection) ? 4096 : 0;
}

int psf1_track_scan_voice_gain(unsigned voice)
{
    if (!psf1_track_scan_filter_active || voice >= 24u) return 4096;
    uint32_t selection = requested_tracks.load(std::memory_order_relaxed);
    uint8_t tag = state.voice_tracks[voice];
    int target = selected_track(tag, selection) ? 4096 : 0;
    int &gain = voice_gain[voice];
    if (gain < target) gain = gain + 64 > target ? target : gain + 64;
    else if (gain > target) gain = gain - 64 < target ? target : gain - 64;
    return gain;
}
}
