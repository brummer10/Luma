/*
 * LadspaTestPlugin.c - two plugins in one library: a mono gain with all kinds
 * of port range hints and latency, which can not work in place.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include <stdlib.h>

#include "ladspa.h"

enum { IN, OUT, GAIN, INVERT, STEPS, FREQ, RATE, LATENCY, PORTS };

typedef struct { LADSPA_Data* port[PORTS]; } Gain;

static LADSPA_Handle instantiate(const LADSPA_Descriptor* d, unsigned long sr) {
    (void)d; (void)sr;
    return calloc(1, sizeof(Gain));
}

static void connect_port(LADSPA_Handle h, unsigned long port, LADSPA_Data* data) {
    ((Gain*)h)->port[port] = data;
}

static void run(LADSPA_Handle h, unsigned long n) {
    Gain* g = (Gain*)h;
    const float gain = *g->port[INVERT] > 0 ? -*g->port[GAIN] : *g->port[GAIN];
    /* clears the output first: wrong results when in and out are the same */
    for (unsigned long i = 0; i < n; ++i) g->port[OUT][i] = 0;
    for (unsigned long i = 0; i < n; ++i) g->port[OUT][i] += gain * g->port[IN][i];
    *g->port[LATENCY] = 16;
}

static void cleanup(LADSPA_Handle h) { free(h); }

static const LADSPA_PortDescriptor ports[PORTS] = {
    LADSPA_PORT_INPUT | LADSPA_PORT_AUDIO, LADSPA_PORT_OUTPUT | LADSPA_PORT_AUDIO,
    LADSPA_PORT_INPUT | LADSPA_PORT_CONTROL, LADSPA_PORT_INPUT | LADSPA_PORT_CONTROL,
    LADSPA_PORT_INPUT | LADSPA_PORT_CONTROL, LADSPA_PORT_INPUT | LADSPA_PORT_CONTROL,
    LADSPA_PORT_INPUT | LADSPA_PORT_CONTROL, LADSPA_PORT_OUTPUT | LADSPA_PORT_CONTROL};
static const char* const names[PORTS] = {"In", "Out", "Gain", "Invert", "Steps", "Freq", "Rate", "latency"};

#define BOUNDED (LADSPA_HINT_BOUNDED_BELOW | LADSPA_HINT_BOUNDED_ABOVE)
static const LADSPA_PortRangeHint hints[PORTS] = {
    {0, 0, 0}, {0, 0, 0},
    {BOUNDED | LADSPA_HINT_DEFAULT_MIDDLE, 0, 1},
    {LADSPA_HINT_TOGGLED | LADSPA_HINT_DEFAULT_0, 0, 0},
    {BOUNDED | LADSPA_HINT_INTEGER | LADSPA_HINT_DEFAULT_MAXIMUM, 1, 8},
    {BOUNDED | LADSPA_HINT_LOGARITHMIC | LADSPA_HINT_DEFAULT_MIDDLE, 20, 2000},
    {BOUNDED | LADSPA_HINT_SAMPLE_RATE | LADSPA_HINT_DEFAULT_MAXIMUM, 0, 0.5f},
    {0, 0, 0}};

static const LADSPA_Descriptor descriptors[2] = {
    {4711, "gain", LADSPA_PROPERTY_INPLACE_BROKEN, "Luma Test: Gain", "Luma", "BSD", PORTS, ports,
     names, hints, NULL, instantiate, connect_port, NULL, run, NULL, NULL, NULL, cleanup},
    {4712, "other", 0, "Luma Test: Other", "Luma", "BSD", PORTS, ports,
     names, hints, NULL, instantiate, connect_port, NULL, run, NULL, NULL, NULL, cleanup}};

const LADSPA_Descriptor* ladspa_descriptor(unsigned long i) {
    return i < 2 ? &descriptors[i] : NULL;
}
