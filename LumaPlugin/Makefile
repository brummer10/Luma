
# Makefile for the Luma plugin (VST3 and CLAP through THAP)
#
# SPDX-License-Identifier: BSD-3-Clause

PLUGIN_NAME := Luma
ARCH        := $(shell uname -m)-linux

# check if user is root
user = $(shell whoami)

CXX      ?= g++
LIB_DIR  := ../libxputty/libxputty/
THAP_DIR := ../THAP

PKGS       := lilv-0 cairo x11
PKG_CFLAGS := $(shell pkg-config --cflags $(PKGS))
PKG_LIBS   := $(shell pkg-config --libs $(PKGS))

CXXFLAGS ?= -O2 -fPIC -Wall -std=c++17
CXXFLAGS += -fvisibility=hidden

LUMA_INCL := -I. -I../Luma -I../LV2Host/BackEnds -I../LV2Host/Engines -I../LV2Host/InterFaces \
             -I../LV2Host/Host -I../LV2Host -I$(LIB_DIR)include/
VST3_INCL := $(LUMA_INCL) -I$(THAP_DIR) -I$(THAP_DIR)/vst3
CLAP_INCL := $(LUMA_INCL) -I$(THAP_DIR) -I$(THAP_DIR)/clap -I$(THAP_DIR)/clap/clap

LDFLAGS := -shared $(LIB_DIR)libxputty.a $(PKG_LIBS) -ldl -lm -lpthread

BUILD_DIR   := ../build
VST3_BUNDLE := $(BUILD_DIR)/$(PLUGIN_NAME).vst3
VST3_TARGET := $(VST3_BUNDLE)/Contents/$(ARCH)/$(PLUGIN_NAME).so
CLAP_TARGET := $(BUILD_DIR)/$(PLUGIN_NAME).clap

# everything the plugin is built from: the headers of Luma and of the host
SOURCES := LumaPlugin.cc $(wildcard ../Luma/*.h ../Luma/*.cc ../LV2Host/*.hpp ../LV2Host/*/*.hpp \
           ../LV2Host/BackEnds/*.cpp)

.PHONY: all vst3 clap clean install install-vst3 install-clap

all: vst3 clap

nogui:
	@:

debug:
	@:

vst3: $(VST3_TARGET)

$(VST3_TARGET): vst3/LumaVST3.cpp $(SOURCES)
	$(info $(blue)Build VST3 Plugin $(reset))
	mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -DVST3IPLUG -DISPLUG $(VST3_INCL) $(PKG_CFLAGS) $< -o $@ $(LDFLAGS)

clap: $(CLAP_TARGET)

$(CLAP_TARGET): clap/LumaClap.cpp $(SOURCES)
	$(info $(blue)Build CLAP Plugin $(reset))
	mkdir -p $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) -DCLAPIPLUG -DISPLUG $(CLAP_INCL) $(PKG_CFLAGS) $< -o $@ $(LDFLAGS)

clean:
	rm -rf $(BUILD_DIR)

install: install-vst3 install-clap

uninstall:
	@rm -rf  $(HOME)/.vst3/$(PLUGIN_NAME).vst3
	@rm -rf  $(HOME)/.clap/$(PLUGIN_NAME).clap

install-vst3: $(VST3_TARGET)
  ifneq ($(user),root)
	@$(B_ECHO) "Install $(PLUGIN_NAME).vst3$(reset)"
	mkdir -p $(HOME)/.vst3
	cp -r $(VST3_BUNDLE) $(HOME)/.vst3/
  endif

install-clap: $(CLAP_TARGET)
  ifneq ($(user),root)
	@$(B_ECHO) "Install $(PLUGIN_NAME).clap$(reset)"
	mkdir -p $(HOME)/.clap
	cp $(CLAP_TARGET) $(HOME)/.clap/
  endif
