#include "LzmaDecoder.h"

#if defined(OBSERVER_FWUPDATE) && OBSERVER_FWUPDATE

// Decoder written from Igor Pavlov's LZMA specification, as one function with
// macros rather than helpers: nothing to inline across the RAM boundary, and the
// range coder state stays in registers. The sender script's Python reference
// decoder mirrors it step for step; keep the two in sync.

#define LZ_NUM_STATES 12
#define LZ_POS_BITS_MAX 4
#define LZ_LEN_TO_POS_STATES 4
#define LZ_ALIGN_BITS 4
#define LZ_END_POS_MODEL_INDEX 14
#define LZ_NUM_FULL_DISTANCES (1u << (LZ_END_POS_MODEL_INDEX >> 1))
#define LZ_MATCH_MIN_LEN 2
#define LZ_PROB_INIT 1024
#define LZ_TOP (1u << 24)

#define P_IS_MATCH 0
#define P_IS_REP (P_IS_MATCH + (LZ_NUM_STATES << LZ_POS_BITS_MAX))
#define P_IS_REP_G0 (P_IS_REP + LZ_NUM_STATES)
#define P_IS_REP_G1 (P_IS_REP_G0 + LZ_NUM_STATES)
#define P_IS_REP_G2 (P_IS_REP_G1 + LZ_NUM_STATES)
#define P_IS_REP0_LONG (P_IS_REP_G2 + LZ_NUM_STATES)
#define P_POS_SLOT (P_IS_REP0_LONG + (LZ_NUM_STATES << LZ_POS_BITS_MAX))
#define P_SPEC_POS (P_POS_SLOT + (LZ_LEN_TO_POS_STATES << 6))
#define P_ALIGN (P_SPEC_POS + 1 + LZ_NUM_FULL_DISTANCES - LZ_END_POS_MODEL_INDEX)
#define P_LEN (P_ALIGN + (1u << LZ_ALIGN_BITS))
#define LEN_CHOICE 0
#define LEN_CHOICE2 1
#define LEN_LOW 2
#define LEN_MID (LEN_LOW + (16 << 3))
#define LEN_HIGH (LEN_MID + (16 << 3))
#define LEN_SIZE (LEN_HIGH + 256)
#define P_REP_LEN (P_LEN + LEN_SIZE)
#define P_LITERAL (P_REP_LEN + LEN_SIZE)

uint32_t fwuLzmaProbCount(uint8_t lc, uint8_t lp) { return P_LITERAL + (0x300u << (lc + lp)); }

bool fwuRunsFromRam() {
  uintptr_t a = (uintptr_t)&fwuLzmaDecode;
  uintptr_t b = (uintptr_t)&fwuPageWriterPut;
  uintptr_t c = (uintptr_t)&fwuPageWriterFinish;
  return a >= 0x20000000u && a < 0x20040000u && b >= 0x20000000u && b < 0x20040000u &&
         c >= 0x20000000u && c < 0x20040000u;
}

#define RC_NORMALIZE()                                                                                      \
  if (range < LZ_TOP) {                                                                                     \
    if (in_pos >= in_len) return FWU_LZMA_ERR_INPUT;                                                        \
    range <<= 8;                                                                                            \
    code = (code << 8) | in[in_pos++];                                                                      \
  }

#define RC_BIT(prob_ptr, bit_out)                                                                           \
  do {                                                                                                      \
    uint16_t *pp_ = (prob_ptr);                                                                             \
    uint32_t v_ = *pp_;                                                                                     \
    uint32_t bound_ = (range >> 11) * v_;                                                                   \
    if (code < bound_) {                                                                                    \
      range = bound_;                                                                                       \
      *pp_ = (uint16_t)(v_ + ((2048u - v_) >> 5));                                                          \
      bit_out = 0;                                                                                          \
    } else {                                                                                                \
      range -= bound_;                                                                                      \
      code -= bound_;                                                                                       \
      *pp_ = (uint16_t)(v_ - (v_ >> 5));                                                                    \
      bit_out = 1;                                                                                          \
    }                                                                                                       \
    RC_NORMALIZE();                                                                                         \
  } while (0)

#define RC_BITTREE(probs_base, num_bits, result)                                                            \
  do {                                                                                                      \
    uint32_t m_ = 1;                                                                                        \
    for (uint32_t i_ = 0; i_ < (uint32_t)(num_bits); i_++) {                                                \
      uint32_t b_;                                                                                          \
      RC_BIT((probs_base) + m_, b_);                                                                        \
      m_ = (m_ << 1) + b_;                                                                                  \
    }                                                                                                       \
    result = m_ - (1u << (num_bits));                                                                       \
  } while (0)

#define RC_BITTREE_REV(probs_base, num_bits, result)                                                        \
  do {                                                                                                      \
    uint32_t m_ = 1, s_ = 0;                                                                                \
    for (uint32_t i_ = 0; i_ < (uint32_t)(num_bits); i_++) {                                                \
      uint32_t b_;                                                                                          \
      RC_BIT((probs_base) + m_, b_);                                                                        \
      m_ = (m_ << 1) + b_;                                                                                  \
      s_ |= b_ << i_;                                                                                       \
    }                                                                                                       \
    result = s_;                                                                                            \
  } while (0)

#define LEN_DECODE(base, pos_state, result)                                                                 \
  do {                                                                                                      \
    uint32_t c_;                                                                                            \
    RC_BIT((base) + LEN_CHOICE, c_);                                                                        \
    if (c_ == 0) {                                                                                          \
      RC_BITTREE((base) + LEN_LOW + ((pos_state) << 3), 3, result);                                         \
    } else {                                                                                                \
      RC_BIT((base) + LEN_CHOICE2, c_);                                                                     \
      if (c_ == 0) {                                                                                        \
        RC_BITTREE((base) + LEN_MID + ((pos_state) << 3), 3, result);                                       \
        result += 8;                                                                                        \
      } else {                                                                                              \
        RC_BITTREE((base) + LEN_HIGH, 8, result);                                                           \
        result += 16;                                                                                       \
      }                                                                                                     \
    }                                                                                                       \
  } while (0)

// The window is the dictionary: it is handed to the sink whole each time it
// wraps, and the remainder at the end.
#define WIN_GET(dist) win[(dist) <= wpos ? wpos - (dist) : dict - (dist) + wpos]
#define WIN_PUT(byte)                                                                                       \
  do {                                                                                                      \
    win[wpos++] = (uint8_t)(byte);                                                                          \
    total++;                                                                                                \
    if (wpos == dict) {                                                                                     \
      sink(ctx, win, dict);                                                                                 \
      wpos = 0;                                                                                             \
    }                                                                                                       \
  } while (0)

FWU_RAMFUNC int fwuLzmaDecode(const FwuLzmaParams *p, FwuSinkFn sink, void *ctx) {
  const uint8_t *in = p->in;
  const uint32_t in_len = p->in_len;
  const uint32_t out_len = p->out_len;
  const uint32_t dict = p->dict_size;
  uint8_t *win = p->window;
  uint16_t *probs = p->probs;
  const uint32_t lc = p->lc, lp = p->lp, pb = p->pb;
  if (lc > 8 || lp > 4 || pb > 4 || dict == 0) return FWU_LZMA_ERR_PARAMS;

  const uint32_t nprobs = P_LITERAL + (0x300u << (lc + lp));
  for (uint32_t i = 0; i < nprobs; i++) probs[i] = LZ_PROB_INIT;

  if (in_len < 5 || in[0] != 0) return FWU_LZMA_ERR_DATA;
  uint32_t range = 0xFFFFFFFFu;
  uint32_t code = ((uint32_t)in[1] << 24) | ((uint32_t)in[2] << 16) | ((uint32_t)in[3] << 8) | in[4];
  uint32_t in_pos = 5;
  if (code == range) return FWU_LZMA_ERR_DATA;

  const uint32_t pb_mask = (1u << pb) - 1;
  const uint32_t lp_mask = (1u << lp) - 1;
  uint32_t wpos = 0, total = 0;
  uint32_t state = 0, rep0 = 0, rep1 = 0, rep2 = 0, rep3 = 0;

  while (total < out_len) {
    const uint32_t pos_state = total & pb_mask;
    uint32_t bit;
    RC_BIT(probs + P_IS_MATCH + (state << LZ_POS_BITS_MAX) + pos_state, bit);

    if (bit == 0) {
      const uint32_t prev = total ? WIN_GET(1) : 0;
      uint16_t *lit = probs + P_LITERAL + 0x300u * (((total & lp_mask) << lc) + (prev >> (8 - lc)));
      uint32_t symbol = 1;
      if (state >= 7) {
        uint32_t match_byte = WIN_GET(rep0 + 1);
        do {
          const uint32_t match_bit = (match_byte >> 7) & 1;
          match_byte <<= 1;
          RC_BIT(lit + ((1 + match_bit) << 8) + symbol, bit);
          symbol = (symbol << 1) | bit;
          if (match_bit != bit) break;
        } while (symbol < 0x100);
      }
      while (symbol < 0x100) {
        RC_BIT(lit + symbol, bit);
        symbol = (symbol << 1) | bit;
      }
      WIN_PUT(symbol - 0x100);
      state = state < 4 ? 0 : (state < 10 ? state - 3 : state - 6);
      continue;
    }

    uint32_t len;
    RC_BIT(probs + P_IS_REP + state, bit);
    if (bit) {
      if (total == 0) return FWU_LZMA_ERR_DATA;
      RC_BIT(probs + P_IS_REP_G0 + state, bit);
      if (bit == 0) {
        RC_BIT(probs + P_IS_REP0_LONG + (state << LZ_POS_BITS_MAX) + pos_state, bit);
        if (bit == 0) {
          state = state < 7 ? 9 : 11;
          const uint32_t b = WIN_GET(rep0 + 1);
          WIN_PUT(b);
          continue;
        }
      } else {
        uint32_t dist;
        RC_BIT(probs + P_IS_REP_G1 + state, bit);
        if (bit == 0) {
          dist = rep1;
        } else {
          RC_BIT(probs + P_IS_REP_G2 + state, bit);
          if (bit == 0) {
            dist = rep2;
          } else {
            dist = rep3;
            rep3 = rep2;
          }
          rep2 = rep1;
        }
        rep1 = rep0;
        rep0 = dist;
      }
      LEN_DECODE(probs + P_REP_LEN, pos_state, len);
      state = state < 7 ? 8 : 11;
    } else {
      rep3 = rep2;
      rep2 = rep1;
      rep1 = rep0;
      LEN_DECODE(probs + P_LEN, pos_state, len);
      state = state < 7 ? 7 : 10;

      const uint32_t len_state = len < LZ_LEN_TO_POS_STATES - 1 ? len : LZ_LEN_TO_POS_STATES - 1;
      uint32_t slot;
      RC_BITTREE(probs + P_POS_SLOT + (len_state << 6), 6, slot);
      if (slot < 4) {
        rep0 = slot;
      } else {
        const uint32_t ndirect = (slot >> 1) - 1;
        uint32_t dist = (2 | (slot & 1)) << ndirect;
        uint32_t r;
        if (slot < LZ_END_POS_MODEL_INDEX) {
          RC_BITTREE_REV(probs + P_SPEC_POS + dist - slot, ndirect, r);
          dist += r;
        } else {
          uint32_t nbits = ndirect - LZ_ALIGN_BITS;
          uint32_t direct = 0;
          do {
            range >>= 1;
            code -= range;
            const uint32_t t = 0 - (code >> 31);
            code += range & t;
            if (code == range) return FWU_LZMA_ERR_DATA;
            RC_NORMALIZE();
            direct = (direct << 1) + (t + 1);
          } while (--nbits);
          dist += direct << LZ_ALIGN_BITS;
          RC_BITTREE_REV(probs + P_ALIGN, LZ_ALIGN_BITS, r);
          dist += r;
        }
        rep0 = dist;
      }
    }

    // Also rejects the end marker (0xFFFFFFFF): the stream must not end before out_len.
    if (rep0 >= dict || rep0 >= total) return FWU_LZMA_ERR_DATA;
    len += LZ_MATCH_MIN_LEN;
    if (len > out_len - total) return FWU_LZMA_ERR_DATA;
    const uint32_t dist = rep0 + 1;
    while (len--) {
      const uint32_t b = WIN_GET(dist);
      WIN_PUT(b);
    }
  }

  if (wpos) sink(ctx, win, wpos);
  return FWU_LZMA_OK;
}

// xz's ARM-Thumb BCJ decoder: a BL instruction pair carries an absolute target
// in the stream and gets its PC-relative offset back. Scans even offsets only;
// returns how many leading bytes are final (a pair straddling the end waits).
FWU_RAMFUNC static uint32_t armThumbDecode(uint8_t *buf, uint32_t size, uint32_t now_pos) {
  uint32_t i = 0;
  for (; i + 4 <= size; i += 2) {
    if ((buf[i + 1] & 0xF8) == 0xF0 && (buf[i + 3] & 0xF8) == 0xF8) {
      uint32_t src = (((uint32_t)buf[i + 1] & 7) << 19) | ((uint32_t)buf[i + 0] << 11) |
                     (((uint32_t)buf[i + 3] & 7) << 8) | (uint32_t)buf[i + 2];
      src <<= 1;
      uint32_t dest = src - (now_pos + i + 4);
      dest >>= 1;
      buf[i + 1] = (uint8_t)(0xF0 | ((dest >> 19) & 0x7));
      buf[i + 0] = (uint8_t)(dest >> 11);
      buf[i + 3] = (uint8_t)(0xF8 | ((dest >> 8) & 0x7));
      buf[i + 2] = (uint8_t)dest;
      i += 2;
    }
  }
  return i;
}

FWU_RAMFUNC static void pageWriterDrain(FwuPageWriter *w, bool final) {
  if (w->bcj) {
    w->filtered += armThumbDecode(w->buf + w->filtered, w->fill - w->filtered, w->offset + w->filtered);
  } else {
    w->filtered = w->fill;
  }
  if (final) w->filtered = w->fill; // a trailing partial pair passes through unfiltered, as in xz
  while (w->filtered >= FWU_PAGE_SIZE || (final && w->fill > 0)) {
    const uint32_t n = w->fill < FWU_PAGE_SIZE ? w->fill : FWU_PAGE_SIZE;
    w->emit(w->emit_ctx, w->offset, w->buf, n);
    for (uint32_t i = n; i < w->fill; i++) w->buf[i - n] = w->buf[i];
    w->fill -= n;
    w->filtered = w->filtered > n ? w->filtered - n : 0;
    w->offset += n;
  }
}

FWU_RAMFUNC void fwuPageWriterInit(FwuPageWriter *w, uint8_t bcj, FwuEmitFn emit, void *emit_ctx) {
  w->fill = 0;
  w->filtered = 0;
  w->offset = 0;
  w->bcj = bcj;
  w->emit = emit;
  w->emit_ctx = emit_ctx;
}

FWU_RAMFUNC void fwuPageWriterPut(void *writer, const uint8_t *data, uint32_t len) {
  FwuPageWriter *w = (FwuPageWriter *)writer;
  while (len) {
    const uint32_t room = FWU_PAGE_SIZE + 4 - w->fill;
    const uint32_t n = len < room ? len : room;
    for (uint32_t i = 0; i < n; i++) w->buf[w->fill + i] = data[i];
    w->fill += n;
    data += n;
    len -= n;
    if (w->fill == FWU_PAGE_SIZE + 4) pageWriterDrain(w, false);
  }
}

FWU_RAMFUNC void fwuPageWriterFinish(FwuPageWriter *w) { pageWriterDrain(w, true); }

#endif
