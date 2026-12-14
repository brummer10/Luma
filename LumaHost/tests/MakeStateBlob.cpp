// MakeStateBlob.cpp - a session directory as the state block of the plugin, see ClapHostTest.cpp

#include "PluginState.h"
#include <cstdio>
int main(int, char** argv) { std::string b, e; if (!pluginstate::pack(argv[1], b, e)) { puts(e.c_str()); return 1; }
  FILE* f = fopen(argv[2], "wb"); fwrite(b.data(), 1, b.size(), f); fclose(f); return 0; }
