
# check if user is root
user = $(shell whoami)

NAME = Luma
EXEC_NAME  = $(shell echo $(NAME) | tr A-Z a-z)

PREFIX ?= /usr
BIN_DIR ?= $(PREFIX)/bin
SHARE_DIR ?= $(PREFIX)/share
DESKAPPS_DIR ?= $(SHARE_DIR)/applications
PIXMAPS_DIR ?= $(SHARE_DIR)/pixmaps

LIB_DIR   := ../libxputty/libxputty/
HEADER_DIR := $(LIB_DIR)include/
BUILD_DIR   := ../bin
RESOURCES_DIR :=./Resources/
RESOURCES  := $(wildcard $(RESOURCES_DIR)*.png)

include ../ysfx.mk

CXX      := g++
TARGET   := $(BUILD_DIR)/luma
INCL     := -I. -I../LumaHost/BackEnds -I../LumaHost/Engines -I../LumaHost/InterFaces \
            -I../LumaHost/ClapHost -I../LumaHost/Vst3Host -I../LumaHost/Vst2Host -I../THAP/vst2 -I../LumaHost/LV2Host \
            -I../LumaHost -I../THAP/clap -I../THAP/vst3 -I$(HEADER_DIR) \
            -I../LumaHost/JsfxHost -I../LumaHost/LadspaHost $(YSFX_INCL)

# Default packages (GUI build)
PKGS := jack lilv-0

GTK2CXXFLAGS :=
EXTRA_DEFS   :=

# Detect NOGUI target
ifneq (,$(findstring nogui,$(MAKECMDGOALS)))
    $(info $(blue)Building in NO-GUI mode $(reset))
    SRC      := ./NoGui/main.cpp
    EXTRA_DEFS += -DNOGUI
else
	SRC      := main.cpp
	PKGS += cairo x11
	XPUTTY := -L. $(LIB_DIR)libxputty.a
    # GTK2 auto-detect (only if not clean and not nogui)
    ifeq (,$(findstring clean,$(MAKECMDGOALS)))
    ifeq (,$(findstring install,$(MAKECMDGOALS)))
    ifeq (,$(findstring uninstall,$(MAKECMDGOALS)))
        GTK2_FOUND := $(shell pkg-config --exists gtk+-2.0 && echo 1)
        ifeq ($(GTK2_FOUND),1)
            $(info $(blue)GTK2 found — enabling GTK support $(reset))
            PKGS += gtk+-2.0
            GTK2CXXFLAGS += -DHAVE_GTK2 -Wno-deprecated-declarations
        else
            $(info $(red)GTK2 not found — building X11 only $(reset))
        endif
    endif
    endif
    endif
endif

OBJ      := $(SRC:.cpp=.o)
DEP      := $(OBJ:.o=.d)

PKG_CFLAGS := $(shell pkg-config --cflags $(PKGS))
PKG_LIBS   := $(shell pkg-config --libs   $(PKGS))

CXXFLAGS += -std=c++17 -Wall -Wextra -O2 $(EXTRA_DEFS)
LDFLAGS  := -ldl -lm -lpthread

.DEFAULT_GOAL := all

all: $(TARGET)

standalone: all

nogui: clean all

$(TARGET): $(OBJ) $(YSFX_LIB)
	mkdir -p $(BUILD_DIR)
	$(CXX) $(OBJ) $(XPUTTY) $(YSFX_LIB) -o $@ $(PKG_LIBS) $(YSFX_LIBS) $(LDFLAGS)

%.o: %.cpp
	$(info $(blue)Build Stand-alone $(reset))
	$(CXX) $(CXXFLAGS) $(GTK2CXXFLAGS) $(INCL) $(PKG_CFLAGS) -MMD -MP -c $< -o $@

-include $(DEP)

debug: CXXFLAGS := -std=c++17 -Wall -Wextra -g -O0 -DDEBUG
debug: clean all

clean:
	rm -f $(TARGET) $(OBJ) $(DEP) ./NoGui/main.d ./NoGui/main.o 

vst3:
	@:
install-vst3:
	@:
clap:
	@:
install-clap:
	@:

install : install-standalone

install-standalone:
ifneq ("$(wildcard ./$(BUILD_DIR))","")
  ifeq ($(user),root)
	@$(B_ECHO) "Install Luma$(reset)"
	$(QUIET)mkdir -p $(DESTDIR)$(BIN_DIR)
	$(QUIET)cp ./$(BUILD_DIR)/$(EXEC_NAME) $(DESTDIR)$(BIN_DIR)/$(EXEC_NAME)
	$(QUIET)mkdir -p $(DESTDIR)$(DESKAPPS_DIR)
	$(QUIET)cp $(NAME).desktop $(DESTDIR)$(DESKAPPS_DIR)
	$(QUIET)cp $(NAME)-Patchbay.desktop $(DESTDIR)$(DESKAPPS_DIR)
	$(QUIET)mkdir -p $(DESTDIR)$(PIXMAPS_DIR)
	$(QUIET)cp $(RESOURCES_DIR)$(NAME).svg $(DESTDIR)$(PIXMAPS_DIR)
	$(QUIET)update-desktop-database || true
	@$(B_ECHO) "=================== DONE =======================$(reset)"
  else
	@$(B_ECHO) "To install Luma standalone run sudo make install-standalone $(reset)"
  endif
else
	@$(B_ECHO) ". . , you must build first$(reset)"
endif

uninstall :
ifeq ($(user),root)
	@rm -rf $(DESTDIR)$(BIN_DIR)/$(EXEC_NAME)
	@rm -rf $(DESTDIR)$(DESKAPPS_DIR)/$(NAME).desktop
	@rm -rf $(DESTDIR)$(DESKAPPS_DIR)/$(NAME)-Patchbay.desktop
	@rm -rf $(DESTDIR)$(PIXMAPS_DIR)/$(NAME).svg
	@rm -rf $(DESTDIR)$(PIXMAPS_DIR)/$(NAME).png
	@rm -rf $(addprefix $(SHARE_DIR)/, $(MSGOBJS))
	@$(B_ECHO) "=================== DONE =======================$(reset)"
endif

.PHONY: all clean debug nogui install uninstall
