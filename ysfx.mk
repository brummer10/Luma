# Build the JSFX engine (ysfx, submodule) as a static library without CMake.
# The top level Makefile builds it first (make -f ysfx.mk ysfx-lib),
# Luma/Makefile and LumaPlugin/Makefile include it for the flags and libraries.
#
# SPDX-License-Identifier: BSD-3-Clause
#
# With @gfx: LICE and the headless part of SWELL (no GTK). The build without GUI
# leaves it out. SWELL draws text with "FreeType", which here is stb_truetype
# (LumaHost/JsfxHost/stbft), its own font search replaces Fontconfig.

# the folder of this file, so it works from every Makefile
YSFX_ROOT  := $(patsubst %/,%,$(dir $(lastword $(MAKEFILE_LIST))))
YSFX_DIR   := $(YSFX_ROOT)/ysfx
YSFX_WDL   := $(YSFX_DIR)/thirdparty/WDL/source
ifneq (,$(findstring nogui,$(MAKECMDGOALS)))
    override YSFX_GFX := 0
else
    YSFX_GFX ?= 1
endif
YSFX_BUILD := $(YSFX_ROOT)/bin/ysfx-gfx$(YSFX_GFX)
YSFX_LIB   := $(YSFX_BUILD)/libysfx.a
YSFX_INCL  := -I$(YSFX_DIR)/include

YSFX_CXX_SRC := $(addprefix $(YSFX_DIR)/sources/, \
    ysfx.cpp ysfx_config.cpp ysfx_midi.cpp ysfx_reader.cpp ysfx_parse.cpp \
    ysfx_parse_menu.cpp ysfx_preset.cpp ysfx_audio_wav.cpp ysfx_audio_flac.cpp \
    ysfx_utils.cpp ysfx_utils_fts.cpp ysfx_api_eel.cpp ysfx_gmem.cpp \
    ysfx_api_reaper.cpp ysfx_api_file.cpp ysfx_api_gfx.cpp ysfx_eel_utils.cpp \
    ysfx_preprocess.cpp)

YSFX_C_SRC := $(YSFX_WDL)/WDL/fft.c $(addprefix $(YSFX_WDL)/WDL/eel2/, \
    nseel-caltab.c nseel-cfunc.c nseel-compiler.c nseel-eval.c nseel-lextab.c \
    nseel-ram.c nseel-yylex.c)

YSFX_FLAGS := -O2 -fPIC -fsigned-char -fvisibility=hidden -w \
    -DWDL_FFT_REALSIZE=8 -DWDL_LINEPARSE_ATOF=ysfx_wdl_atof \
    -DNSEEL_ATOF=ysfx_wdl_atof -D_FILE_OFFSET_BITS=64 \
    -I$(YSFX_DIR)/include -I$(YSFX_DIR)/sources -I$(YSFX_WDL) \
    -I$(YSFX_DIR)/thirdparty/dr_libs

ifeq ($(YSFX_GFX),1)
YSFX_CXX_SRC += $(wildcard $(YSFX_DIR)/sources/lice_stb/*.cpp) \
    $(addprefix $(YSFX_WDL)/WDL/lice/, lice.cpp lice_arc.cpp lice_colorspace.cpp \
        lice_image.cpp lice_line.cpp lice_palette.cpp lice_texgen.cpp lice_text.cpp \
        lice_textnew.cpp) \
    $(addprefix $(YSFX_WDL)/WDL/swell/, swell.cpp swell-ini.cpp swell-gdi-lice.cpp \
        swell-generic-headless.cpp swell-appstub-generic.cpp swell-dlg-generic.cpp \
        swell-gdi-generic.cpp swell-kb-generic.cpp swell-menu-generic.cpp \
        swell-misc-generic.cpp swell-miscdlg-generic.cpp swell-modstub-generic.cpp \
        swell-wnd-generic.cpp)
YSFX_STBFT := $(YSFX_ROOT)/LumaHost/JsfxHost/stbft
YSFX_FLAGS += -DSWELL_LICE_GDI -DSWELL_FREETYPE \
    -I$(YSFX_STBFT) -I$(YSFX_DIR)/thirdparty/stb
YSFX_LIBS :=
else
YSFX_FLAGS += -DYSFX_NO_GFX
YSFX_LIBS :=
endif

YSFX_OBJ := $(addprefix $(YSFX_BUILD)/, $(notdir $(YSFX_CXX_SRC:.cpp=.o) $(YSFX_C_SRC:.c=.o)))

# on x86_64 the EEL2 compiler needs its assembler part
ifeq ($(shell uname -m),x86_64)
    YSFX_OBJ += $(YSFX_BUILD)/asm-nseel-x64-sse.o
endif

vpath %.cpp $(YSFX_DIR)/sources $(YSFX_DIR)/sources/lice_stb $(YSFX_WDL)/WDL/lice $(YSFX_WDL)/WDL/swell
vpath %.c $(YSFX_WDL)/WDL $(YSFX_WDL)/WDL/eel2

# ysfx has submodules of its own, only dr_libs (WAV/FLAC reader) is needed here
YSFX_DR := $(YSFX_DIR)/thirdparty/dr_libs/dr_wav.h

$(YSFX_DR):
	git -C $(YSFX_ROOT) submodule update --init ysfx
	git -C $(YSFX_DIR) submodule update --init thirdparty/dr_libs

# The EEL2 of ysfx merges string literals which are equal up to their first NUL.
# Effects keep binary tables in such strings (ReEQ2: its filters blow up).
# Fixed in the current WDL, patch that line in the submodule until ysfx has it.
YSFX_STRINGS := $(YSFX_WDL)/WDL/eel2/eel_strings.h
YSFX_FIX := $(YSFX_BUILD)/.eel-strings-fixed

$(YSFX_FIX): $(YSFX_ROOT)/ysfx.mk | $(YSFX_DR) $(YSFX_BUILD)
	@sed -i 's|!strcmp(s->Get(),ns->Get())) break;|s->GetLength() == l \&\& !memcmp(s->Get(),ns->Get(),l)) break; /* luma-fix */|' $(YSFX_STRINGS)
	@grep -q '!memcmp(s->Get(),ns->Get(),l' $(YSFX_STRINGS) || { echo "ysfx: check the fix for eel_strings.h"; exit 1; }
	@touch $@

# changed flags need new objects
$(YSFX_OBJ): $(YSFX_ROOT)/ysfx.mk $(wildcard $(YSFX_ROOT)/LumaHost/JsfxHost/stbft/*.h) | $(YSFX_DR) $(YSFX_FIX)

$(YSFX_BUILD):
	@mkdir -p $@


$(YSFX_BUILD)/%.o: %.cpp | $(YSFX_BUILD)
	@$(ECHO) "Building object file $(notdir $@) $(reset)"
	@$(CXX) -std=c++17 $(YSFX_FLAGS) -c $< -o $@

$(YSFX_BUILD)/%.o: %.c | $(YSFX_BUILD)
	@$(ECHO) "Building object file $(notdir $@) $(reset)"
	@$(CC) $(YSFX_FLAGS) -c $< -o $@

$(YSFX_BUILD)/asm-nseel-x64-sse.o: $(YSFX_DIR)/sources/eel2-gas/sources/asm-nseel-x64-sse.S | $(YSFX_BUILD)
	@$(CC) $(YSFX_FLAGS) -c $< -o $@

$(YSFX_LIB): $(YSFX_OBJ)
	$(info $(blue) Build static library libysfx.a $(reset))
	@$(AR) rcs $@ $^
	@$(B_ECHO) "=================== DONE =======================$(reset)"

.PHONY: ysfx-lib
ysfx-lib: $(YSFX_LIB)
	@:

# remove the objects and stamps and take the fix out of the submodule again.
# Only a line marked luma-fix is changed back, a fix which comes with ysfx stays.
.PHONY: ysfx-clean
ysfx-clean:
	@rm -rf $(YSFX_ROOT)/bin/ysfx-gfx0 $(YSFX_ROOT)/bin/ysfx-gfx1
	@if [ -f $(YSFX_STRINGS) ]; then \
		sed -i 's|s->GetLength() == l && !memcmp(s->Get(),ns->Get(),l)) break; /\* luma-fix \*/|!strcmp(s->Get(),ns->Get())) break;|' $(YSFX_STRINGS); \
	fi
