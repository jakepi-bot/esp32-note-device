// The IMA ADPCM coder both ends of a note share.
//
// A note is written to the card compressed (4 bits a sample, a quarter of PCM16)
// and the same file is played back through the speaker, so the decoder has to
// live beside the encoder rather than on the hub. Both sides keep the state the
// other reconstructs: the step index follows the code's own table, so a block
// the encoder wrote decodes to the samples it chose.
#pragma once

#include <cstdint>

namespace hgp::notes {

inline constexpr int kAdpcmStepTable[89] = {
    7,     8,     9,     10,    11,    12,    13,    14,    16,    17,    19,    21,    23,
    25,    28,    31,    34,    37,    41,    45,    50,    55,    60,    66,    73,    80,
    88,    97,    107,   118,   130,   143,   157,   173,   190,   209,   230,   253,   279,
    307,   337,   371,   408,   449,   494,   544,   598,   658,   724,   796,   876,   963,
    1060,  1166,  1282,  1411,  1552,  1707,  1878,  2066,  2272,  2499,  2749,  3024,  3327,
    3660,  4026,  4428,  4871,  5358,  5894,  6484,  7132,  7845,  8630,  9493,  10442, 11487,
    12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767};
inline constexpr int8_t kAdpcmIndexTable[16] = {-1, -1, -1, -1, 2, 4, 6, 8,
                                                -1, -1, -1, -1, 2, 4, 6, 8};

// The coder's state, carried block to block.
struct AdpcmState {
  int32_t prev = 0;
  int index = 0;
};

// One 4-bit code for `sample`, and the state the next code starts from.
inline uint8_t adpcm_encode(AdpcmState& st, int32_t sample) {
  const int32_t step = kAdpcmStepTable[st.index];
  int32_t diff = sample - st.prev;
  uint8_t sign = 0;
  if (diff < 0) {
    sign = 8;  // the code's top bit is the sign
    diff = -diff;
  }
  uint8_t delta = 0;
  int32_t vpdiff = step >> 3;
  if (diff >= step) {
    delta |= 4;
    diff -= step;
    vpdiff += step;
  }
  const int32_t step2 = step >> 1;
  if (diff >= step2) {
    delta |= 2;
    diff -= step2;
    vpdiff += step2;
  }
  const int32_t step4 = step2 >> 1;
  if (diff >= step4) {
    delta |= 1;
    vpdiff += step4;
  }
  st.prev += sign ? -vpdiff : vpdiff;
  if (st.prev > 32767) st.prev = 32767;
  if (st.prev < -32768) st.prev = -32768;
  st.index += kAdpcmIndexTable[delta | sign];
  if (st.index < 0) st.index = 0;
  if (st.index > 88) st.index = 88;
  return static_cast<uint8_t>(sign | delta);
}

// One sample back from a code; the exact mirror of adpcm_encode().
inline int16_t adpcm_decode(AdpcmState& st, uint8_t code) {
  const int32_t step = kAdpcmStepTable[st.index];
  int32_t vpdiff = step >> 3;
  if (code & 4) vpdiff += step;
  if (code & 2) vpdiff += step >> 1;
  if (code & 1) vpdiff += step >> 2;
  if (code & 8) {
    st.prev -= vpdiff;
  } else {
    st.prev += vpdiff;
  }
  if (st.prev > 32767) st.prev = 32767;
  if (st.prev < -32768) st.prev = -32768;
  st.index += kAdpcmIndexTable[code & 0x0f];
  if (st.index < 0) st.index = 0;
  if (st.index > 88) st.index = 88;
  return static_cast<int16_t>(st.prev);
}

}  // namespace hgp::notes
