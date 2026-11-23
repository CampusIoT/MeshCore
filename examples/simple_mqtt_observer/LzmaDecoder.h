#pragma once

// Raw LZMA1 decoder plus the ARM-Thumb branch filter, for the observer's MQTT
// firmware update (FwUpdate). Written so that the whole decode path can run
// from RAM while the application flash it was loaded from is being erased:
// every function on that path is FWU_RAMFUNC, uses no constant tables in flash,
// and calls nothing outside RAM except through the caller's function pointers.

#include <stddef.h>
#include <stdint.h>

// Placed in .data so the startup code copies it to RAM. Loop-to-memset and
// jump-table generation are disabled: both would pull in code or tables that
// live in flash. long_call because RAM is far out of BL range from flash. The
// attribute goes on both the declaration and the definition.
#define FWU_RAMFUNC                                                                                         \
  __attribute__((section(".data.fwu_ramfunc"), noinline, long_call,                                        \
                 optimize("-fno-tree-loop-distribute-patterns", "-fno-jump-tables")))

// RAM address range, to check at run time that the decode path really landed there.
bool fwuRunsFromRam();

#define FWU_LZMA_OK 0
#define FWU_LZMA_ERR_INPUT -1    // ran out of compressed bytes
#define FWU_LZMA_ERR_DATA -2     // corrupt stream (bad distance, early end marker, range coder)
#define FWU_LZMA_ERR_PARAMS -3   // lc/lp/pb/dictionary out of range

// Receives decoded bytes. Called each time the dictionary window wraps and
// once at the end; `data` is only valid during the call.
typedef void (*FwuSinkFn)(void *ctx, const uint8_t *data, uint32_t len);

struct FwuLzmaParams {
  const uint8_t *in;  // raw LZMA1 stream, no header
  uint32_t in_len;
  uint32_t out_len;   // exact decoded size; decoding stops there
  uint32_t dict_size; // also the window size
  uint8_t lc, lp, pb;
  uint8_t *window;    // dict_size bytes
  uint16_t *probs;    // fwuLzmaProbCount(lc, lp) entries
};

uint32_t fwuLzmaProbCount(uint8_t lc, uint8_t lp);

int fwuLzmaDecode(const FwuLzmaParams *p, FwuSinkFn sink, void *ctx) FWU_RAMFUNC;

// Turns a firmware stream back from the xz ARM-Thumb BCJ filter, as a stream:
// bytes go in through fwuPageWriterPut() and leave in whole pages through
// `emit`, filtered. The last page is emitted short by fwuPageWriterFinish().
#define FWU_PAGE_SIZE 4096

typedef void (*FwuEmitFn)(void *ctx, uint32_t offset, const uint8_t *data, uint32_t len);

struct FwuPageWriter {
  uint8_t buf[FWU_PAGE_SIZE + 8];
  uint32_t fill;     // bytes held in buf
  uint32_t filtered; // leading bytes of buf already filtered
  uint32_t offset;   // stream offset of buf[0]
  uint8_t bcj;       // 1 = undo the ARM-Thumb filter
  FwuEmitFn emit;
  void *emit_ctx;
};

void fwuPageWriterInit(FwuPageWriter *w, uint8_t bcj, FwuEmitFn emit, void *emit_ctx) FWU_RAMFUNC;
void fwuPageWriterPut(void *writer, const uint8_t *data, uint32_t len) FWU_RAMFUNC;
void fwuPageWriterFinish(FwuPageWriter *w) FWU_RAMFUNC;
