CONFIG ?= dvm
OUT := build/$(CONFIG)

.PHONY: all clean distclean host

all: $(OUT)/build.ninja
	ninja -C $(OUT)

$(OUT)/build.ninja: boards/configs/$(CONFIG)/defconfig
	cmake -S kernel/nuttx -B $(OUT) -G Ninja \
		-DBOARD_CONFIG="$(CURDIR)/boards/configs/$(CONFIG)"

clean:
	@if test -f $(OUT)/build.ninja; then ninja -C $(OUT) clean; fi

distclean:
	rm -rf build/dvm build/dvm-nsh build/host

host:
	cmake -S tests -B build/host -G Ninja
	ninja -C build/host
	ctest --test-dir build/host --output-on-failure
