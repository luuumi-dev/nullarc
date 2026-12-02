# Makefile for AMD RDNA 3 (Radeon 780M) macOS Driver Project

CXX ?= clang++
CXXFLAGS ?= -std=c++17 -Wall -Wextra -Werror -O2
INCLUDES = -Isrc -Isrc/amd -Isrc/uapi -Isrc/winsys

TEST_BIN_DIR = build/tests
TESTS = $(TEST_BIN_DIR)/test_rdna3_discovery_uma \
        $(TEST_BIN_DIR)/test_rdna3_ip_dcn \
        $(TEST_BIN_DIR)/test_rdna3_ucode \
        $(TEST_BIN_DIR)/test_r3n_abi \
        $(TEST_BIN_DIR)/test_phx_topology \
        $(TEST_BIN_DIR)/test_wait_seq \
        $(TEST_BIN_DIR)/test_phx_gpu_queue \
        $(TEST_BIN_DIR)/test_phx_pending_fences \
        $(TEST_BIN_DIR)/test_hdmi_modeset_validation \
        $(VCN_TESTS)

VCN_TESTS = $(TEST_BIN_DIR)/test_rdna3_vcn_firmware \
        $(TEST_BIN_DIR)/test_phx_vcn40 \
        $(TEST_BIN_DIR)/test_phx_vcn_msg \
        $(TEST_BIN_DIR)/test_phx_vcn_queue \
        $(TEST_BIN_DIR)/test_phx_vcn_session \
        $(TEST_BIN_DIR)/test_phx_bitstream \
        $(TEST_BIN_DIR)/test_phx_h264_parser \
        $(TEST_BIN_DIR)/test_phx_h264_vcn \
        $(TEST_BIN_DIR)/test_phx_h264_pipeline \
        $(TEST_BIN_DIR)/test_phx_hevc_parser \
        $(TEST_BIN_DIR)/test_phx_hevc_vcn \
        $(TEST_BIN_DIR)/test_phx_hevc_pipeline \
        $(TEST_BIN_DIR)/test_phx_vcn_vram_device

# VCN 4.0.2 decode: every test runs under ASan/UBSan and stops at the first report.
VCN_SAN = -fsanitize=address,undefined -fno-sanitize-recover=all

VCN_DECODE_SRCS = src/vcn/phx_vcn_vram_device.cpp src/vcn/phx_video_decoder.cpp \
        src/vcn/phx_h264_decoder.cpp src/vcn/phx_h264_vcn.cpp src/vcn/phx_h264_parser.cpp \
        src/vcn/phx_hevc_decoder.cpp src/vcn/phx_hevc_vcn.cpp src/vcn/phx_hevc_parser.cpp \
        src/vcn/phx_vcn_session.cpp src/vcn/phx_vcn_ring_transport.cpp

.PHONY: all test clean kext fixtures test-vcn vcn-tools

all: test

$(TEST_BIN_DIR):
	mkdir -p $(TEST_BIN_DIR)

$(TEST_BIN_DIR)/test_hdmi_modeset_validation: tests/test_hdmi_modeset_validation.cpp $(wildcard src/amd/phx_*.h) | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES) $< -o $@

$(TEST_BIN_DIR)/test_phx_pending_fences: tests/test_phx_pending_fences.cpp src/phxbringup/PhxPendingFences.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES) $< -o $@

$(TEST_BIN_DIR)/test_phx_gpu_queue: tests/test_phx_gpu_queue.cpp src/phxbringup/PhxGpuQueue.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES) $< -o $@

$(TEST_BIN_DIR)/test_wait_seq: tests/test_wait_seq.cpp | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES) $^ -o $@ -lpthread

$(TEST_BIN_DIR)/test_phx_topology: tests/test_phx_topology.cpp | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES) $^ -o $@

$(TEST_BIN_DIR)/test_rdna3_discovery_uma: src/amd/rdna3_ip_discovery.cpp src/amd/rdna3_rebar_uma.cpp tests/test_rdna3_discovery_uma.cpp | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES) $^ -o $@

$(TEST_BIN_DIR)/test_rdna3_ip_dcn: src/amd/rdna3_ip_blocks.cpp src/amd/rdna3_dcn314_scanout.cpp src/amd/rdna3_rebar_uma.cpp tests/test_rdna3_ip_dcn.cpp | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES) $^ -o $@

$(TEST_BIN_DIR)/test_rdna3_ucode: src/amd/rdna3_ucode_extract.cpp tests/test_rdna3_ucode.cpp | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES) $^ -o $@

# VCN unit tests: the stack bottom-up (firmware metadata, boot plan, message, queue, session, bitstream,
# H.264 and HEVC parsers, decoders, pipelines, VRAM device).
$(TEST_BIN_DIR)/test_rdna3_vcn_firmware: src/amd/rdna3_vcn_firmware.cpp src/amd/rdna3_vcn_firmware.h src/amd/rdna3_chip_profile.h tests/test_rdna3_vcn_firmware.cpp | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) $(VCN_SAN) $(INCLUDES) src/amd/rdna3_vcn_firmware.cpp tests/test_rdna3_vcn_firmware.cpp -o $@

$(TEST_BIN_DIR)/test_phx_vcn40: tests/test_phx_vcn40.cpp tests/phx_vcn40_expected.h src/amd/phx_vcn40.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) $(VCN_SAN) $(INCLUDES) $< -o $@

$(TEST_BIN_DIR)/test_phx_vcn_msg: tests/test_phx_vcn_msg.cpp tests/phx_vcn_msg_mesa.h src/amd/phx_vcn_msg.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) $(VCN_SAN) $(INCLUDES) $< -o $@

$(TEST_BIN_DIR)/test_phx_vcn_queue: tests/test_phx_vcn_queue.cpp src/phxbringup/PhxVcnQueue.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) $(VCN_SAN) $(INCLUDES) $< -o $@

$(TEST_BIN_DIR)/test_phx_vcn_session: tests/test_phx_vcn_session.cpp src/vcn/phx_vcn_session.cpp src/vcn/phx_vcn_session.h src/amd/phx_vcn_msg.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) $(VCN_SAN) $(INCLUDES) tests/test_phx_vcn_session.cpp src/vcn/phx_vcn_session.cpp -o $@

$(TEST_BIN_DIR)/test_phx_bitstream: tests/test_phx_bitstream.cpp src/vcn/phx_bitstream.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) $(VCN_SAN) $(INCLUDES) $< -o $@

$(TEST_BIN_DIR)/test_phx_h264_parser: tests/test_phx_h264_parser.cpp tests/phx_h264_sample_trace.h src/vcn/phx_h264_parser.cpp src/vcn/phx_h264_parser.h src/vcn/phx_bitstream.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) $(VCN_SAN) $(INCLUDES) -Itests tests/test_phx_h264_parser.cpp src/vcn/phx_h264_parser.cpp -o $@

$(TEST_BIN_DIR)/test_phx_h264_vcn: tests/test_phx_h264_vcn.cpp src/vcn/phx_h264_vcn.cpp src/vcn/phx_h264_vcn.h src/vcn/phx_h264_parser.h src/vcn/phx_vcn_session.h src/amd/phx_vcn_msg.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) $(VCN_SAN) $(INCLUDES) tests/test_phx_h264_vcn.cpp src/vcn/phx_h264_vcn.cpp -o $@

$(TEST_BIN_DIR)/test_phx_h264_pipeline: tests/test_phx_h264_pipeline.cpp src/vcn/phx_h264_decoder.cpp src/vcn/phx_h264_decoder.h src/vcn/phx_h264_vcn.cpp src/vcn/phx_h264_vcn.h src/vcn/phx_h264_parser.cpp src/vcn/phx_h264_parser.h src/vcn/phx_vcn_session.cpp src/vcn/phx_vcn_session.h src/vcn/phx_vcn_ring_transport.cpp src/vcn/phx_vcn_ring_transport.h src/phxbringup/PhxVcnQueue.h src/amd/phx_vcn_msg.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) $(VCN_SAN) $(INCLUDES) tests/test_phx_h264_pipeline.cpp src/vcn/phx_h264_decoder.cpp src/vcn/phx_h264_vcn.cpp src/vcn/phx_h264_parser.cpp src/vcn/phx_vcn_session.cpp src/vcn/phx_vcn_ring_transport.cpp -o $@

$(TEST_BIN_DIR)/test_phx_hevc_parser: tests/test_phx_hevc_parser.cpp src/vcn/phx_hevc_parser.cpp src/vcn/phx_hevc_parser.h src/vcn/phx_bitstream.h src/amd/phx_vcn_msg.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) $(VCN_SAN) $(INCLUDES) tests/test_phx_hevc_parser.cpp src/vcn/phx_hevc_parser.cpp -o $@

$(TEST_BIN_DIR)/test_phx_hevc_vcn: tests/test_phx_hevc_vcn.cpp src/vcn/phx_hevc_vcn.cpp src/vcn/phx_hevc_vcn.h src/vcn/phx_hevc_parser.h src/vcn/phx_h264_vcn.h src/vcn/phx_vcn_session.cpp src/vcn/phx_vcn_session.h src/amd/phx_vcn_msg.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) $(VCN_SAN) $(INCLUDES) tests/test_phx_hevc_vcn.cpp src/vcn/phx_hevc_vcn.cpp src/vcn/phx_vcn_session.cpp -o $@

$(TEST_BIN_DIR)/test_phx_hevc_pipeline: tests/test_phx_hevc_pipeline.cpp src/vcn/phx_hevc_decoder.cpp src/vcn/phx_hevc_decoder.h src/vcn/phx_hevc_vcn.cpp src/vcn/phx_hevc_vcn.h src/vcn/phx_hevc_parser.cpp src/vcn/phx_hevc_parser.h src/vcn/phx_h264_vcn.cpp src/vcn/phx_h264_vcn.h src/vcn/phx_vcn_session.cpp src/vcn/phx_vcn_session.h src/vcn/phx_vcn_ring_transport.cpp src/vcn/phx_vcn_ring_transport.h src/phxbringup/PhxVcnQueue.h src/amd/phx_vcn_msg.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) $(VCN_SAN) $(INCLUDES) tests/test_phx_hevc_pipeline.cpp src/vcn/phx_hevc_decoder.cpp src/vcn/phx_hevc_vcn.cpp src/vcn/phx_hevc_parser.cpp src/vcn/phx_h264_vcn.cpp src/vcn/phx_vcn_session.cpp src/vcn/phx_vcn_ring_transport.cpp -o $@

$(TEST_BIN_DIR)/test_phx_vcn_vram_device: tests/test_phx_vcn_vram_device.cpp src/vcn/phx_vcn_vram_device.cpp src/vcn/phx_vcn_vram_device.h $(VCN_DECODE_SRCS) src/vcn/phx_bitstream.h src/vcn/phx_video_decoder.h src/vcn/phx_h264_decoder.h src/vcn/phx_h264_vcn.h src/vcn/phx_h264_parser.h src/vcn/phx_hevc_decoder.h src/vcn/phx_hevc_vcn.h src/vcn/phx_hevc_parser.h src/vcn/phx_vcn_session.h src/vcn/phx_vcn_ring_transport.h src/phxbringup/PhxVcnQueue.h src/amd/phx_vcn40.h src/amd/phx_vcn_msg.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) $(VCN_SAN) $(INCLUDES) tests/test_phx_vcn_vram_device.cpp $(VCN_DECODE_SRCS) -o $@

# The two Mac tools (IOKit, CoreFoundation): vcnboot brings the VCN up, vcndecode decodes through it.
build/vcnboot: tools/phxctl/vcnboot.cpp src/amd/phx_vcn40.h src/amd/rdna3_vcn_firmware.cpp src/amd/rdna3_vcn_firmware.h src/amd/rdna3_ucode_psp.h | build
	$(CXX) $(CXXFLAGS) $(INCLUDES) tools/phxctl/vcnboot.cpp src/amd/rdna3_vcn_firmware.cpp -framework IOKit -framework CoreFoundation -o $@

build/vcndecode: tools/phxctl/vcndecode.cpp $(VCN_DECODE_SRCS) src/vcn/phx_vcn_vram_device.h src/vcn/phx_video_decoder.h src/vcn/phx_h264_decoder.h src/vcn/phx_h264_vcn.h src/vcn/phx_h264_parser.h src/vcn/phx_hevc_decoder.h src/vcn/phx_hevc_vcn.h src/vcn/phx_hevc_parser.h src/vcn/phx_vcn_session.h src/vcn/phx_vcn_ring_transport.h src/vcn/phx_bitstream.h src/phxbringup/PhxVcnQueue.h src/amd/phx_vcn40.h src/amd/phx_vcn_msg.h | build
	$(CXX) $(CXXFLAGS) $(INCLUDES) tools/phxctl/vcndecode.cpp $(VCN_DECODE_SRCS) -framework IOKit -framework CoreFoundation -o $@

build:
	mkdir -p $@

.PHONY: test-vcn
test-vcn: $(VCN_TESTS)
	python3 -B tests/test_phx_vcn40_tool.py
	python3 -B tests/test_phx_vcndecode_tool.py
	python3 -B tests/test_phx_vcn_smu_power.py
	@for t in $(VCN_TESTS); do \
		echo "Running $$t..."; \
		$$t || exit 1; \
	done

.PHONY: vcn-tools
vcn-tools: build/vcnboot build/vcndecode

$(TEST_BIN_DIR)/test_r3n_abi: src/uapi/r3n_user_client.cpp src/winsys/radv_r3n_winsys.cpp tests/test_r3n_abi.cpp | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES) $^ -o $@

test: $(TESTS) test-panel-timing
	python3 tests/test_firebat_ec.py
	python3 tests/test_texture_metadata.py
	python3 tests/test_accelerator_selection.py
	python3 tests/test_native_bo_lifetime.py
	python3 tests/test_native_stop.py
	python3 tests/test_native_vm.py
	python3 tests/test_native_sysmem.py
	python3 tests/test_native_submit.py
	python3 tests/test_install_safety.py
	python3 tests/test_release_pci_matches.py
	python3 tests/test_ue200watch.py
	python3 tests/test_phxboot_watch.py
	python3 tests/test_render_encoding_failure.py
	python3 tests/test_render_load_failure.py
	python3 tests/test_format_view_clear.py
	python3 tests/test_render_surface_clear.py
	python3 tests/test_scanout_dump.py
	python3 tests/test_phxctl_cli.py
	python3 tests/test_bringup_failures.py
	@echo "=== Running RDNA 3 Driver Unit Tests ==="
	@for t in $(TESTS); do \
		echo "Running $$t..."; \
		$$t || exit 1; \
	done
	@echo "All unit tests passed successfully!"

fixtures:
	bash tools/fetch_test_firmware.sh tests/fixtures/phoenix

kext:
	@echo "Building PhxBringup.kext..."
	python3 tools/build_kext.py

clean:
	rm -rf build/

.PHONY: test-panel-timing
test-panel-timing: | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) -fsanitize=address,undefined -fno-sanitize-recover=all tests/test_upstream34_panel_timing.cpp -o $(TEST_BIN_DIR)/test_panel_timing
	$(TEST_BIN_DIR)/test_panel_timing
	python3 tests/test_upstream34_panel_callbacks.py
