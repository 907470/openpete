/* core/record/bk2_movie.c - see bk2_movie.h.
 *
 * Format reference (Octoshock 2.9.1):
 *
 *   [Input]
 *   LogKey:#Disc Select|Open|Close|Reset|#P1 LStick X|P1 LStick Y|...|P1 MODE|
 *   |    1,...|  128,  128,  128,  128,.................|
 *   |    1,...|  128,  128,  128,  128,.....S...X.......|
 *   ...
 *   [/Input]
 *
 * The LogKey line declares two segments. Segment 0 (system bus) holds the
 * disc-select int + 3 buttons; we ignore it. Segment 1 (P1) holds 4 analog
 * ints (LX, LY, RX, RY - default 128) then 17 digital chars in this order:
 *   Up, Down, Left, Right, Select, Start,
 *   Square, Triangle, Circle, Cross,
 *   L1, R1, L2, R2, L3, R3, MODE
 *
 * "MODE" is the BizHawk analog-toggle key, not a real PSX pad bit; we drop
 * it. Each digital position is a single character: '.' = released, anything
 * else = pressed. We only check `c != '.'` so we don't depend on which
 * letter BizHawk picked for each button.
 *
 * The output bitfield uses the same convention as PsyCross's keyboard
 * reader (PsyX_Pad_UpdateKeyboardInput in
 * third_party/PsyCross/src/pad/PsyX_pad.cpp): start at 0xFFFF,
 * AND off the bit for each pressed button.
 */
#include "bk2_movie.h"
#include "openpete_log.h"

#include "miniz.h"

#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* P1-segment digital position -> PSX pad bitmask (released-when-set). */
static const uint16_t kBk2P1DigitalMask[16] = {
    0x0010, /* 0  Up      */
    0x0040, /* 1  Down    */
    0x0080, /* 2  Left    */
    0x0020, /* 3  Right   */
    0x0001, /* 4  Select  */
    0x0008, /* 5  Start   */
    0x8000, /* 6  Square  */
    0x1000, /* 7  Triangle*/
    0x2000, /* 8  Circle  */
    0x4000, /* 9  Cross   */
    0x0400, /* 10 L1      */
    0x0800, /* 11 R1      */
    0x0100, /* 12 L2      */
    0x0200, /* 13 R2      */
    0x0002, /* 14 L3      */
    0x0004, /* 15 R3      */
    /* index 16 is MODE - not a PSX bit; handled by stopping the loop at 16. */
};

/** @brief Read one analog axis: blanks, an optional sign, digits, then any text up to its comma.
 *
 * The value is clamped to 0..255; digits past that value stop
 * accumulating, so no length of digit run overflows.
 * @param pp The cursor; on success left past the comma.
 * @param end One past the segment's last byte.
 * @param out Receives the clamped value.
 * @return 0, or -1 when the axis has no digit or no comma. */
static int bk2_axis_read(const char** pp, const char* end, uint8_t* out) {
    const char* p = *pp;
    while (p < end && (*p == ' ' || *p == '\t')) p++;
    int neg = 0;
    if (p < end && (*p == '-' || *p == '+')) { neg = (*p == '-'); p++; }
    int val = 0, digits = 0;
    for (; p < end && *p >= '0' && *p <= '9'; p++, digits++)
        if (val <= 255) val = val * 10 + (*p - '0');
    while (p < end && *p != ',') p++;
    if (digits == 0 || p >= end) return -1;
    *pp = p + 1;
    *out = (uint8_t)(neg ? 0 : val > 255 ? 255 : val);
    return 0;
}

/** @brief Decode one player segment of an input line into a bk2_frame_t.
 *
 * The segment starts with 4 comma-terminated analog ints (LX, LY, RX, RY),
 * each clamped to 0..255 (128 = centre), then the digital tail: 16 button
 * characters, '.' released and any other character pressed, followed by
 * the MODE column, which is ignored. @p out is reset to neutral first.
 * @param seg Segment text between two pipes.
 * @param seg_len Length of @p seg.
 * @param out Receives the buttons and axes.
 * @return 0 on success; -1 when an axis lacks its digits or comma, or the
 *         tail is shorter than 16 characters. */
static int bk2_decode_port(const char* seg, size_t seg_len, bk2_frame_t* out) {
    out->buttons = 0xFFFF;
    out->axes[0] = out->axes[1] = out->axes[2] = out->axes[3] = 128;

    /* Parse the 4 analog axes, each an int up to its comma. Octoshock always
     * emits all 4 (default 128); clamp into the PSX 0..255 range. */
    const char* p = seg;
    const char* end = seg + seg_len;
    for (int a = 0; a < 4; a++)
        if (bk2_axis_read(&p, end, &out->axes[a]) != 0) return -1;

    /* Digital tail - 16 buttons, then MODE at index 16. */
    size_t tail_len = (size_t)(end - p);
    if (tail_len < 16) return -1;

    uint16_t bits = 0xFFFF;
    for (int i = 0; i < 16; i++) {
        if (p[i] != '.') {
            bits &= (uint16_t)~kBk2P1DigitalMask[i];
        }
    }
    out->buttons = bits;
    /* MODE column (index 16) is ignored - the pad is always replayed analog. */
    return 0;
}

/** @brief Decode one input line into player 1's frame and, when present, player 2's.
 *
 * The line is "|seg0|seg1|seg2|", scanned within its length without a NUL.
 * Segment 0 is the system bus and is skipped; segment 1 is player 1 and
 * segment 2, when the movie declares one, is player 2. Both outputs are
 * reset to neutral first; a malformed player 2 segment leaves @p p2 with
 * its buttons released and the axes decoded before the fault.
 * @param line Line text, CR stripped.
 * @param line_len Length of @p line.
 * @param p1 Receives player 1's frame.
 * @param p2 Receives player 2's frame; may be NULL.
 * @param out_ports Receives how many player segments decoded (0, 1 or 2);
 *        may be NULL.
 * @return 0 on success; -1 when the line does not start with '|', has
 *         fewer than two segments, or player 1's segment is malformed. */
static int bk2_decode_frame(const char* line, size_t line_len,
                            bk2_frame_t* p1, bk2_frame_t* p2, int* out_ports) {
    p1->buttons = 0xFFFF;
    p1->axes[0] = p1->axes[1] = p1->axes[2] = p1->axes[3] = 128;
    if (p2) {
        p2->buttons = 0xFFFF;
        p2->axes[0] = p2->axes[1] = p2->axes[2] = p2->axes[3] = 128;
    }
    if (out_ports) *out_ports = 0;

    /* Walk the pipe-delimited segments - bounded scan, no NUL assumption. */
    if (line_len < 3 || line[0] != '|') return -1;
    size_t pos = 1;
    const char* seg[3];
    size_t seg_len[3];
    int nseg = 0;
    while (nseg < 3 && pos < line_len) {
        const char* s0 = line + pos;
        const char* e0 = (const char*)memchr(s0, '|', line_len - pos);
        if (!e0) break;
        seg[nseg] = s0;
        seg_len[nseg] = (size_t)(e0 - s0);
        nseg++;
        pos = (size_t)(e0 - line) + 1;
    }
    if (nseg < 2) return -1;   /* need the system segment and player 1 */

    if (bk2_decode_port(seg[1], seg_len[1], p1) != 0) return -1;
    if (out_ports) *out_ports = 1;

    if (nseg >= 3 && p2 && bk2_decode_port(seg[2], seg_len[2], p2) == 0)
        if (out_ports) *out_ports = 2;
    return 0;
}

/** @brief Return whether a line is an input row: it opens with '|' and its second byte, when it has one, is not '['.
 * @param p The line.
 * @param n Its length; no byte at or past it is read. */
static int bk2_is_input_line(const char* p, size_t n) {
    return n > 0 && p[0] == '|' && (n < 2 || p[1] != '[');
}

int bk2_movie_parse_log(const char* text, size_t len, bk2_movie_t* out) {
    memset(out, 0, sizeof(*out));

    /* First pass: count input lines (lines starting with '|', not '[').
     * The very first '|' line is the LogKey, prefixed by "LogKey:" which
     * starts with 'L' not '|', so we don't need to special-case it. */
    int capacity = 0;
    {
        const char* p = text;
        const char* end = text + len;
        while (p < end) {
            const char* nl = (const char*)memchr(p, '\n', (size_t)(end - p));
            const char* line_end = nl ? nl : end;
            if (bk2_is_input_line(p, (size_t)(line_end - p))) capacity++;
            if (!nl) break;
            p = nl + 1;
        }
    }
    if (capacity == 0) {
        OPL_ERROR_F("bk2", "no input frames found in Input Log.txt");
        return -1;
    }

    out->frames = (bk2_frame_t*)malloc((size_t)capacity * sizeof(bk2_frame_t));
    out->p2_frames = (bk2_frame_t*)malloc((size_t)capacity * sizeof(bk2_frame_t));
    if (!out->frames || !out->p2_frames) {
        OPL_ERROR_F("bk2", "out of memory (%d frames)", capacity);
        free(out->frames); free(out->p2_frames);
        out->frames = out->p2_frames = NULL;
        return -1;
    }

    /* Second pass: decode. */
    int frame_count = 0;
    int first_input = -1;
    int errors = 0;
    const char* p = text;
    const char* end = text + len;
    while (p < end && frame_count < capacity) {
        const char* nl = (const char*)memchr(p, '\n', (size_t)(end - p));
        const char* line_end = nl ? nl : end;
        size_t line_len = (size_t)(line_end - p);
        /* Strip trailing CR (BizHawk writes CRLF). */
        if (line_len > 0 && p[line_len - 1] == '\r') line_len--;

        if (bk2_is_input_line(p, line_len)) {
            bk2_frame_t fr, fr2;
            int ports = 0;
            if (bk2_decode_frame(p, line_len, &fr, &fr2, &ports) != 0) {
                if (errors < 3) {
                    OPL_ERROR_F("bk2", "malformed frame at index %d (skipped)",
                                frame_count);
                }
                errors++;
                fr.buttons = 0xFFFF;
                fr.axes[0] = fr.axes[1] = fr.axes[2] = fr.axes[3] = 128;
                fr2 = fr;
            }
            if (ports >= 2 && out->players < 2) out->players = 2;
            out->frames[frame_count] = fr;
            out->p2_frames[frame_count] = fr2;
            /* "Has input" for first-input offset detection: a button down OR
             * any stick off-centre (an analog-only movie still has a start). */
            int has_input = (fr.buttons != 0xFFFF) ||
                            fr.axes[0] != 128 || fr.axes[1] != 128 ||
                            fr.axes[2] != 128 || fr.axes[3] != 128;
            if (first_input < 0 && has_input) first_input = frame_count;
            frame_count++;
        }
        if (!nl) break;
        p = nl + 1;
    }

    out->frame_count = frame_count;
    out->first_input_frame = (first_input >= 0) ? first_input : frame_count;
    if (errors > 0) {
        OPL_ERROR_F("bk2", "%d malformed frame(s) total", errors);
    }
    return 0;
}

/** @brief Read an unsigned decimal within a text's bytes, without a NUL.
 *
 * Leading spaces and tabs are skipped.
 * @param p The text.
 * @param end One past the text's last byte.
 * @param out Receives the value.
 * @return 0, or -1 when no digit follows the blanks or the value exceeds INT_MAX. */
static int dec_read(const char* p, const char* end, int* out) {
    int64_t v = 0;
    while (p < end && (*p == ' ' || *p == '\t')) p++;
    const char* q = p;
    for (; q < end && *q >= '0' && *q <= '9'; q++) {
        v = v * 10 + (*q - '0');
        if (v > INT_MAX) return -1;
    }
    if (q == p) return -1;
    *out = (int)v;
    return 0;
}

/** @brief Find a Header.txt line opening with a key and return the text after the key.
 *
 * @param hdr Header text, not NUL-terminated.
 * @param size Length of @p hdr.
 * @param key The key with its trailing space, e.g. "LoadDelay ".
 * @return The first character after the key on the first matching line, or
 *         NULL when no line opens with it. */
static const char* header_value(const char* hdr, size_t size, const char* key) {
    const size_t klen = strlen(key);
    for (size_t i = 0; i + klen < size; i++) {
        if ((i == 0 || hdr[i - 1] == '\n') && memcmp(hdr + i, key, klen) == 0)
            return hdr + i + klen;
    }
    return NULL;
}

/** @brief Return the row key a Header.txt "OpenpeteFeedKey" value names.
 *
 * @param v The text after the key, or NULL when the header has no such line.
 * @param end One past the header's last byte.
 * @return BK2_ROW_KEY_VBL for "vbl", BK2_ROW_KEY_CONSUME for "consume",
 *         else BK2_ROW_KEY_FRAME. */
static bk2_row_key_t row_key_of(const char* v, const char* end) {
    if (!v) return BK2_ROW_KEY_FRAME;
    const size_t left = (size_t)(end - v);
    if (left >= 7 && memcmp(v, "consume", 7) == 0) return BK2_ROW_KEY_CONSUME;
    if (left >= 3 && memcmp(v, "vbl", 3) == 0) return BK2_ROW_KEY_VBL;
    return BK2_ROW_KEY_FRAME;
}

/** @brief Append one group's row count to the movie, growing the array by doubling.
 * @param m The movie.
 * @param cap The array's capacity, updated on growth.
 * @param n The row count.
 * @param path The movie, for the log line.
 * @return 0, or -1 when the allocation fails, logged. */
static int bk2_group_push(bk2_movie_t* m, int* cap, int n, const char* path) {
    if (m->group_count == *cap) {
        const int c = *cap ? *cap * 2 : 1024;
        int* grown = (int*)realloc(m->group_rows, (size_t)c * sizeof *grown);
        if (!grown) { OPL_ERROR_F("bk2", "%s: out of memory reading groups", path); return -1; }
        m->group_rows = grown;
        *cap = c;
    }
    m->group_rows[m->group_count++] = n;
    return 0;
}

/** @brief Parse an "Input Groups.txt" blob into the movie's (E, j) groups.
 *
 * One decimal row count per line, group 0 first; blank lines and lines
 * opening with '#' are skipped. The counts must sum to the movie's rows.
 * @param text The entry's text, not NUL-terminated.
 * @param len Length of @p text.
 * @param path The movie, for the log line.
 * @param m The movie, frames already parsed; receives group_count,
 *        group_rows and group_first.
 * @return 0 when the groups cover the rows exactly, -1 otherwise, logged. */
static int bk2_parse_groups(const char* text, size_t len, const char* path,
                            bk2_movie_t* m) {
    int cap = 0;
    int64_t total = 0;
    for (size_t i = 0; i < len; ) {
        size_t e = i;
        while (e < len && text[e] != '\n') e++;
        size_t k = i;
        while (k < e && (text[k] == ' ' || text[k] == '\t' || text[k] == '\r')) k++;
        if (k < e && text[k] != '#') {
            if (text[k] < '0' || text[k] > '9') {
                OPL_ERROR_F("bk2", "%s: Input Groups.txt line at byte %zu is not a row count", path, i);
                return -1;
            }
            int n = 0;
            if (dec_read(text + k, text + len, &n) != 0) {
                OPL_ERROR_F("bk2", "%s: Input Groups.txt row count at byte %zu exceeds %d", path, i, INT_MAX);
                return -1;
            }
            if (bk2_group_push(m, &cap, n, path) != 0) return -1;
            total += n;
        }
        i = e + 1;
    }
    if (total != m->frame_count || m->group_count == 0) {
        OPL_ERROR_F("bk2", "%s: Input Groups.txt counts %lld rows in %d groups; the Input Log holds %d",
                    path, (long long)total, m->group_count, m->frame_count);
        return -1;
    }
    m->group_first = (int*)malloc((size_t)m->group_count * sizeof *m->group_first);
    if (!m->group_first) { OPL_ERROR_F("bk2", "%s: out of memory reading groups", path); return -1; }
    int at = 0;
    for (int g = 0; g < m->group_count; g++) { m->group_first[g] = at; at += m->group_rows[g]; }
    return 0;
}

int bk2_movie_group_row(const bk2_movie_t* m, int g, unsigned j) {
    if (g < 0) return -1;
    if (g >= m->group_count) return m->frame_count;
    const unsigned n = (unsigned)m->group_rows[g];
    if (g == m->group_count - 1 && j >= n) return m->frame_count;
    if (n == 0u) return m->group_first[g] > 0 ? m->group_first[g] - 1 : 0;
    return m->group_first[g] + (int)(j < n ? j : n - 1u);
}

int bk2_movie_load(const char* path, bk2_movie_t* out) {
    memset(out, 0, sizeof(*out));

    mz_zip_archive zip;
    memset(&zip, 0, sizeof(zip));
    if (!mz_zip_reader_init_file(&zip, path, 0)) {
        OPL_ERROR_F("bk2", "cannot open %s as zip: %s",
                    path, mz_zip_get_error_string(mz_zip_get_last_error(&zip)));
        return -1;
    }

    size_t log_size = 0;
    void* log_data = mz_zip_reader_extract_file_to_heap(
        &zip, "Input Log.txt", &log_size, 0);
    if (!log_data) {
        OPL_ERROR_F("bk2", "%s has no 'Input Log.txt' entry: %s",
                    path,
                    mz_zip_get_error_string(mz_zip_get_last_error(&zip)));
        mz_zip_reader_end(&zip);
        return -1;
    }

    int rc = bk2_movie_parse_log((const char*)log_data, log_size, out);
    mz_free(log_data);

    /* Header.txt is optional metadata; replay depends on two lines: the load
     * delay the movie was recorded under (absent = instant) and the counter
     * its rows are indexed by (absent = one row per yield). */
    size_t hdr_size = 0;
    char* hdr = (char*)mz_zip_reader_extract_file_to_heap(&zip, "Header.txt",
                                                          &hdr_size, 0);
    if (hdr) {
        const char* v = header_value(hdr, hdr_size, "LoadDelay ");
        if (v && dec_read(v, hdr + hdr_size, &out->load_delay) != 0) {
            OPL_ERROR_F("bk2", "%s: Header.txt LoadDelay is not a count up to %d; read as absent", path, INT_MAX);
            out->load_delay = 0;
        }
        out->row_key = row_key_of(header_value(hdr, hdr_size, "OpenpeteFeedKey "),
                                  hdr + hdr_size);
        mz_free(hdr);
    }
    /* A consume-keyed movie's rows are grouped by E; the groups are required. */
    if (rc == 0 && out->row_key == BK2_ROW_KEY_CONSUME) {
        size_t gsz = 0;
        char* groups = (char*)mz_zip_reader_extract_file_to_heap(&zip, "Input Groups.txt", &gsz, 0);
        if (!groups) {
            OPL_ERROR_F("bk2", "%s is keyed on consume but has no 'Input Groups.txt' entry", path);
            rc = -1;
        } else {
            rc = bk2_parse_groups(groups, gsz, path, out);
            mz_free(groups);
        }
        if (rc != 0) bk2_movie_free(out);
    }
    mz_zip_reader_end(&zip);
    return rc;
}

void bk2_movie_free(bk2_movie_t* m) {
    if (!m) return;
    free(m->frames);
    free(m->p2_frames);
    free(m->group_rows);
    free(m->group_first);
    memset(m, 0, sizeof(*m));
}
