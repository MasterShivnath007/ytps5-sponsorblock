/*
 * ytps5 direct HTMLScriptExecute hook.
 *
 * Compiled to a position-independent .text blob and copied into the supported app
 * process. The injector installs a small stub that puts the Ytps5Direct state
 * pointer in R8 and jumps here:
 *
 *     void ytps5_html_hook(void *self, void *content, void *location,
 *                          int is_external, Ytps5Direct *state);
 *
 * This file must not reference globals, string literals or external
 * functions. Everything comes from the state pointer.
 */
#include "../common/ytps5_direct.h"

typedef void (*execute_fn)(void *self, void *content, void *location,
                           int is_external);

static int user_pointer(uint64_t addr) {
  return addr >= 0x10000ULL && addr < 0x0000800000000000ULL;
}

static void copy_bytes(void *dst, const void *src, uint64_t len) {
  unsigned char *d = (unsigned char *)dst;
  const unsigned char *s = (const unsigned char *)src;
  while (len--) *d++ = *s++;
}

static int looks_like_text(const unsigned char *data, uint64_t len) {
  uint64_t sample = len < 64 ? len : 64;
  uint64_t printable = 0;
  for (uint64_t i = 0; i < sample; ++i) {
    unsigned char c = data[i];
    if ((c >= 0x20 && c < 0x7f) || c == '\t' || c == '\r' || c == '\n') {
      ++printable;
    }
  }
  return printable * 2 >= sample;
}

void ytps5_html_hook(void *self, void *content, void *location,
                     int is_external, Ytps5Direct *st) {
  execute_fn real = (execute_fn)st->orig_execute;

  st->calls++;

  if (!real || !content || !st->malloc_fn || !st->payload ||
      !st->payload_len) {
    if (real) real(self, content, location, is_external);
    return;
  }

  /* Inject into every eligible script, like the original 1.0.0 build. The
   * payload's own window.__YTPS5_SPONSORBLOCK_LOADED__ guard prevents a second
   * run per realm, so covering multiple script contexts is safe - and it is
   * what actually gets JSON.parse hooked in the context that parses ads. */

  if (!user_pointer((uint64_t)content)) {
    st->skipped++;
    real(self, content, location, is_external);
    return;
  }

  /* This Cobalt build uses the libc++ std::string layout (little-endian):
   *   long  : +0x00 cap (LSB = long flag), +0x08 size, +0x10 data pointer
   *   short : low byte of +0x00 = (size << 1), data inline at +0x01
   * Confirmed on-device: +0x00 = 0x681 (long), +0x08 = 1652 = script size. */
  uint64_t raw_cap = *(const uint64_t *)((const char *)content + 0x00);
  uint64_t size;
  uint64_t data;
  if (raw_cap & 1ULL) {
    size = *(const uint64_t *)((const char *)content + 0x08);
    data = *(const uint64_t *)((const char *)content + 0x10);
  } else {
    size = (uint64_t)(((const unsigned char *)content)[0] >> 1);
    data = (uint64_t)content + 1;
  }

  /* Large bundles (the ~1 MB main page) are already covered by the payload
   * installed from the earlier small bootstrap scripts. Rewriting them hits a
   * string/allocator path that corrupts memory, so leave them untouched. */
  if (!user_pointer(data) || size == 0 || size > (512ULL << 10)) {
    st->skipped++;
    real(self, content, location, is_external);
    return;
  }

  if (!looks_like_text((const unsigned char *)data, size)) {
    st->skipped++;
    real(self, content, location, is_external);
    return;
  }

  uint64_t total = st->payload_len + 1 + size;
  if (total > (8ULL << 20)) {
    st->skipped++;
    real(self, content, location, is_external);
    return;
  }

  char *buffer = (char *)st->malloc_fn((size_t)(total + 1));
  unsigned char *header = (unsigned char *)st->malloc_fn(0x28);
  if (!buffer || !header) {
    st->errors++;
    if (st->free_fn) {
      if (buffer) st->free_fn(buffer);
      if (header) st->free_fn(header);
    }
    real(self, content, location, is_external);
    return;
  }

  copy_bytes(buffer, st->payload, st->payload_len);
  buffer[st->payload_len] = '\n';
  copy_bytes(buffer + st->payload_len + 1, (const void *)data, size);
  buffer[total] = '\0';

  copy_bytes(header, content, 0x28);
  *(uint64_t *)(header + 0x00) = total | 1ULL;      /* cap, keep libc++ long flag */
  *(uint64_t *)(header + 0x08) = total;              /* size */
  *(uint64_t *)(header + 0x10) = (uint64_t)buffer;   /* data pointer */

  st->injected++;
  st->last_self = (uint64_t)self;
  st->last_size = size;
  st->last_total = total;

  real(self, header, location, is_external);
}
