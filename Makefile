.PHONY: help emu emu-run emu-test qemu-build qemu-fetch-roms qemu-run qemu-run-custom qemu-run-display qemu-run-lvgl qemu-run-audio-photo qemu-run-voice-chat qemu-test fw-build fw-docker-build local-rt-download local-rt-up local-rt-down local-rt-logs release-bundle docs-fetch docs-build docs-serve clean

ROM ?= qemu/roms/display_audio_photo-esp_vocat-16mb.img

help:
	@echo "CustomVoCat targets:"
	@echo ""
	@echo "  QEMU Hardware Emulator (runs REAL ESP32-S3 .bin firmwares):"
	@echo "    make qemu-build             - Build custom ESP-VoCat qemu-system-xtensa"
	@echo "    make qemu-fetch-roms        - Download official Espressif ESP-VoCat v1.2 binaries"
	@echo "    make qemu-run-custom        - Run OUR CustomVoCat firmware in QEMU GUI (+ Web/MCP on :8080)"
	@echo "    make qemu-run-display       - Run official ESP-BSP Display Animation in QEMU GUI"
	@echo "    make qemu-run-lvgl          - Run official ESP-BSP LVGL Demos (Touch) in QEMU GUI"
	@echo "    make qemu-run-audio-photo   - Run official ESP-BSP Display+Audio+Photo in QEMU GUI"
	@echo "    make qemu-run ROM=<file>    - Run ANY ESP-VoCat .bin/.img in QEMU GUI"
	@echo "    make qemu-test              - Automated headless QEMU verification on official binaries"
	@echo ""
	@echo "  Native HAL Simulator (fast <1s iteration on app/src/):"
	@echo "    make emu                    - Build native HAL simulator + QEMU SHM bridge"
	@echo "    make emu-run                - Launch native HAL simulator GUI"
	@echo "    make emu-test               - Run automated HAL simulator smoke test"
	@echo ""
	@echo "  Firmware, Local AI Server & Docs:"
	@echo "    make fw-build               - Build ESP-IDF firmware (local ESP-IDF >= 5.5)"
	@echo "    make fw-docker-build        - Build ESP-IDF firmware via espressif/idf:release-v5.5 Docker"
	@echo "    make local-rt-download      - Download Qwen3.5-9B-Q4_K_M.gguf for local Realtime server"
	@echo "    make local-rt-up            - Start local Qwen3.5 (Vulkan) + Whisper + Piper server (:8765)"
	@echo "    make local-rt-down          - Stop local Realtime server"
	@echo "    make local-rt-logs          - Tail local Realtime server logs"
	@echo "    make release-bundle         - Build offline Docker release bundle (Realtime+UPnP+SearMCP+SearXNG)"
	@echo "    make docs-serve             - Serve MkDocs user docs (ReadTheDocs theme) on http://127.0.0.1:8000"
	@echo "    make docs-build             - Build static MkDocs user docs into docs/ (GitHub Pages)"
	@echo "    make docs-fetch             - Download official ESP-VoCat v1.2 PDF schematics & specs"
	@echo "    make clean                  - Remove emulator & firmware build artifacts"

emu:
	$(MAKE) -C emulator

emu-run: emu
	$(MAKE) -C emulator run

emu-test: emu
	$(MAKE) -C emulator test

qemu-build:
	bash qemu/build_qemu.sh

qemu-fetch-roms:
	bash qemu/fetch_official_bins.sh

qemu-run: emu
	python3 emulator/ui/vocat_emu.py --qemu "$(ROM)"

qemu-run-custom: emu
	python3 emulator/ui/vocat_emu.py --qemu firmware/build/custom_vocat-16mb.img --net-port 8080

qemu-run-display: emu
	python3 emulator/ui/vocat_emu.py --qemu qemu/roms/display-esp_vocat-16mb.img

qemu-run-lvgl: emu
	python3 emulator/ui/vocat_emu.py --qemu qemu/roms/display_lvgl_demos-esp_vocat-16mb.img

qemu-run-audio-photo: emu
	python3 emulator/ui/vocat_emu.py --qemu qemu/roms/display_audio_photo-esp_vocat-16mb.img

qemu-run-voice-chat: emu
	python3 emulator/ui/vocat_emu.py --qemu qemu/roms/voice_chat-esp_vocat_v1_2-16mb.img

qemu-test: emu
	python3 emulator/ui/vocat_emu.py --qemu qemu/roms/display-esp_vocat-16mb.img --headless-test --duration 3.5
	python3 emulator/ui/vocat_emu.py --qemu qemu/roms/display_lvgl_demos-esp_vocat-16mb.img --headless-test --duration 3.5
	python3 emulator/ui/vocat_emu.py --qemu qemu/roms/display_audio_photo-esp_vocat-16mb.img --headless-test --duration 4.0
	python3 emulator/ui/vocat_emu.py --qemu qemu/roms/voice_chat-esp_vocat_v1_2-16mb.img --headless-test --duration 5.0

fw-build:
	cd firmware && ([ -f sdkconfig ] || idf.py set-target esp32s3) && idf.py build && \
		idf.py merge-bin -o custom_vocat-16mb.img --fill-flash-size 16MB

fw-docker-build:
	docker run --rm -v "$(CURDIR):/project" -w /project/firmware espressif/idf:release-v5.5 \
		bash -c "([ -f sdkconfig ] || idf.py set-target esp32s3) && idf.py build && idf.py merge-bin -o custom_vocat-16mb.img --fill-flash-size 16MB; rc=\$$?; chown -R $$(id -u):$$(id -g) build managed_components sdkconfig dependencies.lock 2>/dev/null || true; exit \$$rc"

local-rt-download:
	bash realtime_server/download_models.sh 9b

local-rt-up:
	-bash realtime_server/start_playwright_mcp.sh start
	RENDER_GID=$$(getent group render | cut -d: -f3) VIDEO_GID=$$(getent group video | cut -d: -f3) \
		docker compose -f realtime_server/docker-compose.yml up -d --build

local-rt-down:
	docker compose -f realtime_server/docker-compose.yml down
	-bash realtime_server/start_playwright_mcp.sh stop

local-pw-up:
	bash realtime_server/start_playwright_mcp.sh start

local-pw-down:
	bash realtime_server/start_playwright_mcp.sh stop

local-rt-logs:
	docker compose -f realtime_server/docker-compose.yml logs -f

release-bundle:
	bash realtime_server/build_release_bundle.sh

docs-fetch:
	bash notes/reference/fetch_official_docs.sh

MKDOCS_BIN := $(shell if [ -x .venv-docs/bin/mkdocs ]; then echo .venv-docs/bin/mkdocs; else echo mkdocs; fi)

docs-build:
	@if [ ! -x .venv-docs/bin/mkdocs ] && ! command -v mkdocs >/dev/null 2>&1; then \
		python3 -m venv .venv-docs && .venv-docs/bin/pip install -q -r user-docs/requirements.txt; \
	fi
	$(MKDOCS_BIN) build -f user-docs/mkdocs.yml --strict

docs-serve:
	@if [ ! -x .venv-docs/bin/mkdocs ] && ! command -v mkdocs >/dev/null 2>&1; then \
		python3 -m venv .venv-docs && .venv-docs/bin/pip install -q -r user-docs/requirements.txt; \
	fi
	$(MKDOCS_BIN) serve -f user-docs/mkdocs.yml -a 127.0.0.1:8000

clean:
	$(MAKE) -C emulator clean
	rm -rf firmware/build
