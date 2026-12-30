
# Makefile for the Luma plugin (VST3 and CLAP through THAP)
#
# SPDX-License-Identifier: BSD-3-Clause

PLUGIN_NAME := Luma
ARCH        := $(shell uname -m)-linux

include ../ysfx.mk

.DEFAULT_GOAL := all

# check if user is root
user = $(shell whoami)
ifeq ($(user),root)
  PREFIX ?= /usr
  CLAP_INSTALL_DIR ?= $(PREFIX)/lib/clap
  VST3_INSTALL_DIR ?= $(PREFIX)/lib/vst3
else 
  CLAP_INSTALL_DIR ?= $(HOME)/.clap
  VST3_INSTALL_DIR ?= $(HOME)/.vst3
endif

CXX      ?= g++
LIB_DIR  := ../libxputty/libxputty/
THAP_DIR := ../THAP

PKGS       := lilv-0 cairo x11
PKG_CFLAGS := $(shell pkg-config --cflags $(PKGS))
PKG_LIBS   := $(shell pkg-config --libs $(PKGS))

CXXFLAGS ?= -O2 -fPIC -Wall -std=c++17
CXXFLAGS += -fvisibility=hidden

LUMA_INCL := -I. -I../Luma -I../LumaHost/BackEnds -I../LumaHost/Engines -I../LumaHost/InterFaces \
             -I../LumaHost/ClapHost -I../LumaHost/Vst3Host -I../LumaHost/Vst2Host -I$(THAP_DIR)/vst2 -I../LumaHost/LV2Host \
             -I../LumaHost -I$(THAP_DIR)/clap -I$(THAP_DIR)/vst3 -I$(LIB_DIR)include/ \
             -I../LumaHost/JsfxHost -I../LumaHost/LadspaHost $(YSFX_INCL)
VST3_INCL := $(LUMA_INCL) -I$(THAP_DIR) -I$(THAP_DIR)/vst3
CLAP_INCL := $(LUMA_INCL) -I$(THAP_DIR) -I$(THAP_DIR)/clap -I$(THAP_DIR)/clap/clap

LDFLAGS := -shared $(LIB_DIR)libxputty.a $(YSFX_LIB) -Wl,--exclude-libs,ALL $(PKG_LIBS) $(YSFX_LIBS) -ldl -lm -lpthread

BUILD_DIR   := ../bin
VST3_BUNDLE := $(BUILD_DIR)/$(PLUGIN_NAME).vst3
VST3_TARGET := $(VST3_BUNDLE)/Contents/$(ARCH)/$(PLUGIN_NAME).so
CLAP_TARGET := $(BUILD_DIR)/$(PLUGIN_NAME).clap

# everything the plugin is built from: the headers of Luma and of the host
SOURCES := LumaPlugin.cc $(wildcard ../Luma/*.h ../Luma/*.cc ../LumaHost/*.hpp ../LumaHost/*/*.hpp \
           ../LumaHost/BackEnds/*.cpp)

.PHONY: all vst3 clap clean install install-vst3 install-clap

all: vst3 clap

standalone:
	@:
nogui:
	@:

debug:
	@:

vst3: $(VST3_TARGET)

$(VST3_TARGET): vst3/LumaVST3.cpp $(SOURCES) $(YSFX_LIB)
	$(info $(blue)Build VST3 Plugin $(reset))
	mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -DVST3IPLUG -DISPLUG $(VST3_INCL) $(PKG_CFLAGS) $< -o $@ $(LDFLAGS)

clap: $(CLAP_TARGET)

$(CLAP_TARGET): clap/LumaClap.cpp $(SOURCES) $(YSFX_LIB)
	$(info $(blue)Build CLAP Plugin $(reset))
	mkdir -p $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) -DCLAPIPLUG -DISPLUG $(CLAP_INCL) $(PKG_CFLAGS) $< -o $@ $(LDFLAGS)

clean:
	rm -rf $(BUILD_DIR)

install:
	@$(B_ECHO) "To install Luma vst3 run make install-vst3 $(reset)"
	@$(B_ECHO) "To install Luma clap run make install-clap $(reset)"

uninstall:
	@rm -rf  $(VST3_INSTALL_DIR)/$(PLUGIN_NAME).vst3
	@rm -rf  $(CLAP_INSTALL_DIR)/$(PLUGIN_NAME).clap

install-vst3: $(VST3_TARGET)
	@$(B_ECHO) "Install $(PLUGIN_NAME).vst3$(reset)"
	mkdir -p $(DESTDIR)$(VST3_INSTALL_DIR)
	cp -r $(VST3_BUNDLE) $(DESTDIR)$(VST3_INSTALL_DIR)

install-clap: $(CLAP_TARGET)
	@$(B_ECHO) "Install $(PLUGIN_NAME).clap$(reset)"
	mkdir -p $(DESTDIR)$(CLAP_INSTALL_DIR)
	cp $(CLAP_TARGET) $(DESTDIR)$(CLAP_INSTALL_DIR)

install-standalone:
	@:
