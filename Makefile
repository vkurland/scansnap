# ScanSnap S1300 on macOS: the app, the scansnap command and the driver code they share
#
# libusb is linked statically so the binaries run on Macs without Homebrew.

PREFIX   ?= /usr/local
LIBUSB   ?= $(shell pkg-config --variable=prefix libusb-1.0 2>/dev/null || echo /opt/homebrew)
CC       ?= clang
CFLAGS   ?= -O2 -g
CFLAGS   += -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare -std=gnu11 \
            -mmacosx-version-min=26.0 -I$(LIBUSB)/include/libusb-1.0 -Isrc
LDLIBS   = $(LIBUSB)/lib/libusb-1.0.a -lobjc -lz \
           -framework IOKit -framework CoreFoundation -framework Security \
           -framework ApplicationServices -framework ImageIO -framework SystemConfiguration \
           -framework Foundation -framework Vision -framework CoreText \
           -framework FoundationModels -framework NaturalLanguage
SWIFTFLAGS = -O -swift-version 5 -target arm64-apple-macos26.0

BUILD    = build
CORE     = $(BUILD)/s1300.o $(BUILD)/output.o $(BUILD)/imgproc.o $(BUILD)/ocr.o $(BUILD)/batch.o \
           $(BUILD)/serve.o $(BUILD)/escl_client.o $(BUILD)/namer.o

all: $(BUILD)/scansnap app

$(BUILD):
	mkdir -p $@

$(BUILD)/%.o: src/%.c src/*.h | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/%.o: src/%.m src/*.h | $(BUILD)
	$(CC) $(CFLAGS) -fobjc-arc -c $< -o $@

# file names from the text, with Apple's on-device model (Swift only)
$(BUILD)/namer.o: src/namer.swift | $(BUILD)
	swiftc $(SWIFTFLAGS) -parse-as-library -module-name namer -c $< -o $@

# linked by swiftc so the Swift runtime comes along for namer.o
$(BUILD)/scansnap: $(BUILD)/main.o $(CORE)
	swiftc $(SWIFTFLAGS) $^ -o $@ $(LDLIBS)

# ---- ScanSnap.app (SwiftUI front end over the same C driver) ----
APP       = $(BUILD)/ScanSnap.app
APP_SRC   = $(wildcard app/*.swift) src/namer.swift
APP_OBJS  = $(BUILD)/s1300.o $(BUILD)/output.o $(BUILD)/imgproc.o $(BUILD)/ocr.o

app: $(APP)

$(APP): $(APP_SRC) app/Bridge.h app/Info.plist $(APP_OBJS) firmware/1300_0C26.nal $(BUILD)/AppIcon.icns
	rm -rf $@ && mkdir -p $@/Contents/MacOS $@/Contents/Resources
	swiftc $(SWIFTFLAGS) -import-objc-header app/Bridge.h -Xcc -Isrc $(APP_SRC) $(APP_OBJS) \
		$(LDLIBS) -framework SwiftUI -framework AppKit -o $@/Contents/MacOS/ScanSnap
	cp app/Info.plist $@/Contents/
	cp firmware/1300_0C26.nal $(BUILD)/AppIcon.icns $@/Contents/Resources/
	codesign --force --sign - $@

$(BUILD)/AppIcon.icns: tools/makeicon.swift tools/iconset.sh | $(BUILD)
	swift tools/makeicon.swift $(BUILD)/icon1024.png
	tools/iconset.sh $(BUILD)/icon1024.png $@

$(BUILD)/ictest: tools/ictest.swift | $(BUILD)
	swiftc -O $< -o $@

# install for the current user: binary, firmware, LaunchAgent (see install.sh)
install: $(BUILD)/scansnap app
	./install.sh

install-service: $(BUILD)/scansnap app
	./install.sh --service

uninstall:
	./uninstall.sh

# self-contained folder + zip to copy to another Mac. It includes Fujitsu's
# firmware, so keep the zip private.
dist: $(BUILD)/scansnap app
	rm -rf dist && mkdir -p dist/ScanSnap-S1300
	cp $(BUILD)/scansnap install.sh uninstall.sh README.md dist/ScanSnap-S1300/
	ditto $(APP) dist/ScanSnap-S1300/ScanSnap.app
	@if [ -f firmware/1300_0C26.nal ]; then cp firmware/1300_0C26.nal dist/ScanSnap-S1300/; \
	else echo "warning: firmware/1300_0C26.nal missing, the bundle will need it added"; fi
	cd dist && ditto -c -k --keepParent ScanSnap-S1300 ScanSnap-S1300.zip
	@echo "dist/ScanSnap-S1300.zip"

firmware/1300_0C26.nal:
	@echo "firmware/1300_0C26.nal is missing. It is Fujitsu's file and not in this"
	@echo "repository; see the Firmware section of README.md for where to get it."
	@exit 1

clean:
	rm -rf $(BUILD) dist

.PHONY: all app clean install install-service uninstall dist
