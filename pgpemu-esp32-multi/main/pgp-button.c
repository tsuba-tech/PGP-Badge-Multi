#include "pgp-button.h"

#include <string.h>

bool pgp_button_request(pgp_button_request_t *request, uint32_t generation,
                        pgp_led_event_t event, int64_t now_us,
                        const uint8_t *data, uint8_t len,
                        int64_t not_before_us, int64_t expires_us)
{
    if (len > sizeof(request->data)) {
        len = sizeof(request->data);
    }
    /* The payload is randomized, so match the originating LED request. */
    if (request->pending && request->generation == generation &&
        now_us < request->expires_us && request->event == event &&
        (event == PGP_LED_POKEMON || event == PGP_LED_NEW_POKEMON ||
         event == PGP_LED_POKESTOP)) {
        if (expires_us > request->expires_us) {
            request->expires_us = expires_us;
        }
        return true;
    }
    request->pending = true;
    request->generation = generation;
    request->event = event;
    ++request->sequence;
    request->not_before_us = not_before_us;
    request->expires_us = expires_us;
    request->len = len;
    memset(request->data, 0, sizeof(request->data));
    memcpy(request->data, data, len);
    return false;
}

void pgp_button_complete(pgp_button_request_t *request, uint32_t sequence)
{
    if (request->pending && request->sequence == sequence) {
        request->pending = false;
    }
}

void pgp_button_random_press(uint32_t random_start, uint32_t random_length, uint8_t out[2])
{
    unsigned start = random_start % 6;
    unsigned last = start + 4 + random_length % (10 - start - 4);
    uint16_t pattern = 0;
    for (unsigned sample = 0; sample < 10; ++sample) {
        pattern = (uint16_t)(pattern << 1);
        if (sample >= start && sample <= last) {
            pattern |= 1;
        }
    }
    out[0] = (pattern >> 8) & 0x03;
    out[1] = pattern & 0xff;
}
