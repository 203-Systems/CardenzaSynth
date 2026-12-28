#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

#if defined(ESP_PLATFORM)
#include "esp_heap_caps.h"
#endif

// Every oscillator's state (synthinfo, its modulation and breakpoints, about 530 bytes), allocated by
// AMY's alloc_osc through this (amy_config_t's amy_external_osc_alloc_hook, EnsureAmyInitialized) and
// given back when its voice is released. It is read and written every block the oscillator sounds: in PSRAM,
// whose bus the flash code shares, four DX7 tracks rendered about a sixth slower (the stress test,
// 2026-11-04). So internal RAM while that leaves this much, PSRAM after: the rest needs internal RAM
// more (a sample streamed from the card takes up to 16 KB of it above a 40 KB floor, its DMA cannot
// reach PSRAM; then the effects, loading, the drivers).
#define CARDENZA_AMY_OSC_FAST_FLOOR_BYTES (64u * 1024u)

// How many oscillator states and event blocks went to PSRAM because internal RAM was below that floor
// (cardenza_amy_fast_misses): the device layer lets Wi-Fi go when the voices want the RAM it holds
// (Devices/Cardenza/DevicePresence.cpp). Written by the render thread, a 32-bit word; a lost count is
// harmless.
static volatile uint32_t g_cardenza_amy_fast_misses = 0;

uint32_t cardenza_amy_fast_misses(void) { return g_cardenza_amy_fast_misses; }

// More kept free while the synth is silent and the community presence's Wi-Fi is to come up
// (cardenza_amy_set_fast_floor_extra, Devices/Cardenza/DevicePresence.cpp): the voices a project or a
// preset sets up in silence leave room for Wi-Fi and a request; the voices that sound take it back. Less,
// wrapped below 0, while the link's radio is up (Devices/Cardenza/DeviceLink.cpp).
static volatile uint32_t g_cardenza_amy_fast_floor_extra = 0;

void cardenza_amy_set_fast_floor_extra(uint32_t bytes) { g_cardenza_amy_fast_floor_extra = bytes; }

void *cardenza_amy_osc_malloc(uint32_t size) {
#if defined(ESP_PLATFORM)
    const uint32_t fast = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    void *block = NULL;
    const uint32_t avail = heap_caps_get_free_size(fast);
    if (avail >= size + CARDENZA_AMY_OSC_FAST_FLOOR_BYTES + g_cardenza_amy_fast_floor_extra) block = heap_caps_malloc(size, fast);
    else if (avail < size + CARDENZA_AMY_OSC_FAST_FLOOR_BYTES) g_cardenza_amy_fast_misses = g_cardenza_amy_fast_misses + 1;
    if (block == NULL) block = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (block == NULL) block = heap_caps_malloc(size, fast);
    return block;
#else
    return malloc(size);
#endif
}

#if defined(ESP_PLATFORM)
// AMY's own allocator, replaced (MALLOC_CAPS_DEFINED, Devices/Cardenza/CMakeLists.txt): AMY uses what it
// gives without checking (instrument_init writes through it at once), and with internal RAM gone an
// engine switch restarted the board (the stress test's worst, 2026-11-04). PSRAM rather than NULL.
void *malloc_caps(uint32_t size, uint32_t flags) {
    void *result = heap_caps_malloc(size, flags);
    if (result == NULL && size != 0) result = heap_caps_malloc(size, MALLOC_CAP_SPIRAM);
    return result;
}

// AMY's 16-byte-aligned blocks (the FM scratch its vector copies walk), the same way.
void *malloc_caps_block(uint32_t size, uint32_t flags) {
    const uint32_t rounded = (size + 15u) & ~15u;
    void *result = heap_caps_aligned_alloc(16, rounded, flags);
    if (result == NULL && size != 0) result = heap_caps_aligned_alloc(16, rounded, MALLOC_CAP_SPIRAM);
    return result;
}
#endif

void amy_platform_init(void) {}
void amy_platform_deinit(void) {}
void amy_update_tasks(void) {}
int16_t *amy_render_audio(void) { return (int16_t *)0; }
size_t amy_i2s_write(const uint8_t *buffer, size_t nbytes) {
    (void)buffer;
    return nbytes;
}

void stop_midi(void) {}
void run_midi(void) {}
void amy_send_midi_note_on(uint16_t osc) { (void)osc; }
void amy_send_midi_note_off(uint16_t osc) { (void)osc; }
void midi_out(uint8_t *bytes, uint16_t len) { (void)bytes; (void)len; }
void midi_local(uint8_t *bytes, uint16_t len) { (void)bytes; (void)len; }

void delay_ms(uint32_t ms) { (void)ms; }
// AMY's event pool (amy_external_delta_alloc_hook): every note, preset and parameter goes to the
// oscillators as deltas, drawn from blocks of 256 (4 KB) that are never given back, and a preset's
// load queues a few hundred for every voice. Each note inserts its deltas into a time-sorted list,
// walked node by node: in PSRAM a note-on cost some 180 us (the stress test's profile, 2026-11-04).
// So internal RAM while that leaves the same floor as the oscillators' state, PSRAM after (the pool
// grows with every voice loaded).
void *cardenza_amy_pool_malloc(uint32_t size) {
#if defined(ESP_PLATFORM)
    const uint32_t fast = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    void *block = NULL;
    const uint32_t avail = heap_caps_get_free_size(fast);
    if (avail >= size + CARDENZA_AMY_OSC_FAST_FLOOR_BYTES + g_cardenza_amy_fast_floor_extra) block = heap_caps_malloc(size, fast);
    else if (avail < size + CARDENZA_AMY_OSC_FAST_FLOOR_BYTES) g_cardenza_amy_fast_misses = g_cardenza_amy_fast_misses + 1;
    if (block == NULL) block = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (block == NULL) block = heap_caps_malloc(size, fast);
    return block;
#else
    return malloc(size);
#endif
}

// ---------------------------------------------------------------------------------------------------
// The runtime's end of an AMY block (FinishAmyBlockNoLock, SynthAudioRuntimeAmy.cpp): it reads AMY's mix
// buses (fbl) into its own float mix itself, so amy_fill_buffer's pass over the block to int16 (with
// the sum of the two cores' buses, the volume and the soft clip, about 0.2 ms a block on the board, the
// stress test's `fi`, 2026-12-01) is left out while nothing of AMY's own bus processing is on.

#include "amy.h"

void amy_block_processed(void);  // amy.c

// What amy_fill_buffer makes of a sample of bus 0 before its soft clip: int16 output per SAMPLE unit,
// through AMY's own fixed-point steps (the volume times 0.1, then S2L).
float cardenza_amy_output_ratio(void) {
    const SAMPLE volume = MUL4_SS(F2S(0.1f), F2S(amy_global.volume[0]));
    const SAMPLE probe = F2S(0.5f);
    return (float)S2L(MUL8_SS(volume, probe)) / (float)probe;
}

// The rest of what amy_fill_buffer does after a block, without its pass over the samples: AMY's clock
// moves on a block. 0, and nothing done, when amy_fill_buffer has to run instead: a timebase reset is
// pending (it rebases the queued events there), a bus has processing of AMY's own on (distortion, EQ,
// chorus, echo, reverb, a postprocess hook), or a sample transfer reads its output.
int cardenza_amy_finish_block(void) {
    if (amy_global.reset_timebase_pending) return 0;
    if (amy_global.transfer_flag != AMY_TRANSFER_TYPE_NONE) return 0;
    if (amy_global.config.amy_external_bus_postprocess_hook != NULL) return 0;
    for (int bus = 0; bus <= amy_global.highest_bus; ++bus) {
        if (amy_global.bus[bus]->dist.stages) return 0;
        if (amy_global.bus[bus]->eq.eq[0] != F2S(1.0f) || amy_global.bus[bus]->eq.eq[1] != F2S(1.0f) || amy_global.bus[bus]->eq.eq[2] != F2S(1.0f)) return 0;
        if (AMY_HAS_CHORUS && amy_global.bus[bus]->chorus.level > 0 && amy_global.bus[bus]->chorus.chorus_delay_lines[0] != NULL) return 0;
        if (AMY_HAS_ECHO && amy_global.bus[bus]->echo.level > 0 && amy_global.bus[bus]->echo.echo_delay_lines[0] != NULL) return 0;
        if (AMY_HAS_REVERB && amy_global.bus[bus]->reverb.level > 0 && amy_global.bus[bus]->reverb.rev != NULL) return 0;
    }
    amy_block_processed();
    amy_global.total_blocks++;
    amy_global.total_samples = amy_global.total_blocks * AMY_BLOCK_SIZE;
    amy_global.time = amy_global.total_samples * (1.0f / AMY_SAMPLE_RATE);
    return 1;
}
