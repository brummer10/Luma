// A small VST2 plugin for Vst2HostTest: stereo gain, MIDI through, a chunk as
// state, an editor which only has a size.

#include <cstring>

#include "Vst2Api.hpp"

namespace {
struct Plugin {
    AEffect fx;
    audioMasterCallback master;
    float gain = 0.5f;
    vst2::EditorRect rect{0, 0, 200, 320};
};
Plugin* self(AEffect* e) { return static_cast<Plugin*>(e->object); }

intptr_t dispatch(AEffect* e, int op, int, intptr_t value, void* ptr, float) {
    Plugin* p = self(e);
    switch (op) {
        case effGetEffectName: std::strcpy(static_cast<char*>(ptr), "VST2 Test Gain"); return 1;
        case effGetParamName:  std::strcpy(static_cast<char*>(ptr), "Gain"); return 1;
        case effCanDo:
            return !std::strcmp(static_cast<char*>(ptr), "receiveVstMidiEvent") ||
                   !std::strcmp(static_cast<char*>(ptr), "sendVstMidiEvent");
        case effProcessEvents: p->master(e, audioMasterProcessEvents, 0, 0, ptr, 0.0f); return 1;
        case vst2::effGetChunkOp: *static_cast<void**>(ptr) = &p->gain; return sizeof(float);
        case vst2::effSetChunkOp:
            if (value == sizeof(float)) std::memcpy(&p->gain, ptr, sizeof(float));
            return 1;
        case effEditGetRect: *static_cast<vst2::EditorRect**>(ptr) = &p->rect; return 1;
        case effEditOpen: return 1;
        case effClose: delete p; return 1;
        default: return 0;
    }
}
void set_param(AEffect* e, int, float v) { self(e)->gain = v; }
float get_param(AEffect* e, int) { return self(e)->gain; }
void process(AEffect* e, float** in, float** out, int n) {
    for (int c = 0; c < 2; ++c)
        for (int i = 0; i < n; ++i) out[c][i] = in[c][i] * self(e)->gain;
}
} // namespace

extern "C" __attribute__((visibility("default"))) AEffect* VSTPluginMain(audioMasterCallback master) {
    Plugin* p = new Plugin;
    std::memset(&p->fx, 0, sizeof(p->fx));
    p->master = master;
    p->fx.magic = kEffectMagic;
    p->fx.dispatcher = dispatch;
    p->fx.setParameter = set_param;
    p->fx.getParameter = get_param;
    p->fx.processReplacing = process;
    p->fx.numParams = 1;
    p->fx.numInputs = p->fx.numOutputs = 2;
    p->fx.flags = effFlagsCanReplacing | effFlagsHasEditor | vst2::flagsProgramChunks;
    p->fx.uniqueID = CCONST('L', 't', 's', 't');
    p->fx.object = p;
    return &p->fx;
}
