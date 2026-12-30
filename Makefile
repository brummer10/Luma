
include libxputty/Build/Makefile.base

NOGOAL := install install-standalone install-vst3 install-clap uninstall all features nogui vst3 clap standalone

SWITCHGOAL := all vst3 clap standalone

PASS := features 

SUBDIR := Luma LumaPlugin

.PHONY: $(SUBDIR) libxputty ysfx-lib recurse 

$(MAKECMDGOALS) recurse: $(SUBDIR)

check-and-reinit-submodules :
ifeq (,$(filter $(NOGOAL),$(MAKECMDGOALS)))
ifeq (,$(findstring clean,$(MAKECMDGOALS)))
	@if git submodule status 2>/dev/null | egrep -q '^[-]|^[+]' ; then \
		echo "$(red)INFO: Need to reinitialize git submodules$(reset)"; \
		git submodule update --init; \
		echo "$(blue)Done$(reset)"; \
	else echo "$(blue)Submodule up to date$(reset)"; \
	fi
endif
endif

libxputty: check-and-reinit-submodules
ifeq (,$(filter $(NOGOAL),$(MAKECMDGOALS)))
ifeq (,$(wildcard ./libxputty/xputty/resources/Luma.png))
	@cp ./Luma/Resources/*.png ./libxputty/xputty/resources/
endif
	@exec $(MAKE) --no-print-directory -j 1 -C $@ $(MAKECMDGOALS)
endif

ifneq (,$(filter $(SWITCHGOAL),$(MAKECMDGOALS)))
ifeq (,$(wildcard ./libxputty/xputty/resources/Luma.png))
	@cp ./Luma/Resources/*.png ./libxputty/xputty/resources/
endif
	@exec $(MAKE) --no-print-directory -j 1 -C $@ all
endif

# the JSFX engine, built before Luma and the plugins. Not -j 1, it can run parallel.
ysfx-lib: check-and-reinit-submodules
ifeq (,$(filter install install-% uninstall features,$(MAKECMDGOALS)))
ifeq (,$(findstring clean,$(MAKECMDGOALS)))
	@test -f ysfx/sources/ysfx.cpp || git submodule update --init ysfx
	@$(MAKE) --no-print-directory -f ysfx.mk ysfx-lib $(if $(filter nogui,$(MAKECMDGOALS)),YSFX_GFX=0)
endif
endif

$(SUBDIR): libxputty ysfx-lib
ifeq (,$(filter $(PASS),$(MAKECMDGOALS)))
	@exec $(MAKE) --no-print-directory -j 1 -C $@ $(MAKECMDGOALS)
endif

clean:
	@rm -f ./libxputty/xputty/resources/Luma.png
	@rm -f ./libxputty/xputty/resources/menu.png
	@$(MAKE) --no-print-directory -f ysfx.mk ysfx-clean


features:

standalone:
	@:
install-standalone:
	@:
vst3:
	@:
install-vst3:
	@:
clap:
	@:
install-clap:
	@:
install:
	@:
