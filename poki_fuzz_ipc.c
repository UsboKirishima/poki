/* poki_fuzz_ipc.c - libFuzzer harness for IPC frame decoder.
 *
 * SPDX-License-Identifier: <LICENSE>
 */
#include "poki_ipc.h"

#include <stddef.h>
#include <stdint.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    pokiIpcFrame f;
    (void)pokiIpcDecode((const unsigned char *)data, size, &f);
    return 0;
}
