# Makefile for AMD RDNA 3 (Radeon 780M) macOS Driver Project

CXX ?= clang++
CXXFLAGS ?= -std=c++17 -Wall -Wextra -Werror -O2
INCLUDES = -Isrc -Isrc/amd -Isrc/uapi -Isrc/winsys

TEST_BIN_DIR = build/tests
TESTS = $(TEST_BIN_DIR)/test_rdna3_discovery_uma \
        $(TEST_BIN_DIR)/test_rdna3_ip_dcn \
        $(TEST_BIN_DIR)/test_rdna3_ucode \
        $(TEST_BIN_DIR)/test_phx_vcn \
        $(TEST_BIN_DIR)/test_r3n_abi \
        $(TEST_BIN_DIR)/test_phx_topology \
        $(TEST_BIN_DIR)/test_wait_seq \
        $(TEST_BIN_DIR)/test_phx_gpu_queue \
        $(TEST_BIN_DIR)/test_phx_vram_registry \
        $(TEST_BIN_DIR)/test_phx_pending_fences \
        $(TEST_BIN_DIR)/test_phx_page_table \
        $(TEST_BIN_DIR)/test_phx_mode_present \
        $(TEST_BIN_DIR)/test_phx_core_model \
        $(TEST_BIN_DIR)/test_phx_display_frontends \
        $(TEST_BIN_DIR)/test_phx_edid \
        $(TEST_BIN_DIR)/test_phx_aux \
        $(TEST_BIN_DIR)/test_phx_dpcd \
        $(TEST_BIN_DIR)/test_phx_hardware_ops \
        $(TEST_BIN_DIR)/test_phx_optional_engines \
        $(TEST_BIN_DIR)/test_phx_offline_matrix \
        $(TEST_BIN_DIR)/test_phx_surface_tracker \
        $(TEST_BIN_DIR)/test_phx_host_transfer_range \
        $(TEST_BIN_DIR)/test_hdmi_modeset_validation

.PHONY: all test clean kext fixtures

all: test

$(TEST_BIN_DIR):
	mkdir -p $(TEST_BIN_DIR)

$(TEST_BIN_DIR)/test_hdmi_modeset_validation: tests/test_hdmi_modeset_validation.cpp $(wildcard src/amd/phx_*.h) | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES) $< -o $@

$(TEST_BIN_DIR)/test_phx_pending_fences: tests/test_phx_pending_fences.cpp src/phxbringup/PhxPendingFences.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES) $< -o $@

$(TEST_BIN_DIR)/test_phx_page_table: tests/test_phx_page_table.cpp src/phxbringup/PhxPageTable.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES) $< -o $@

$(TEST_BIN_DIR)/test_phx_mode_present: tests/test_phx_mode_present.cpp src/phxcommon/PhxMode.h src/phxcommon/PhxPresent.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES) $< -o $@

$(TEST_BIN_DIR)/test_phx_core_model: tests/test_phx_core_model.cpp src/phxcommon/PhxCoreModel.h src/phxcommon/PhxMode.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES) $< -o $@

$(TEST_BIN_DIR)/test_phx_display_frontends: tests/test_phx_display_frontends.cpp src/phxcommon/PhxColorPipeline.h src/phxcommon/PhxDisplayModel.h src/phxcommon/PhxDisplayTopology.h src/phxcommon/PhxFrontendAdapter.h src/phxcommon/PhxPresent.h src/phxcommon/PhxRefreshPolicy.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES) $< -o $@

$(TEST_BIN_DIR)/test_phx_edid: tests/test_phx_edid.cpp src/phxcommon/PhxEdid.h src/phxcommon/PhxDisplayModel.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES) $< -o $@

$(TEST_BIN_DIR)/test_phx_aux: tests/test_phx_aux.cpp src/phxcommon/PhxAux.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES) $< -o $@

$(TEST_BIN_DIR)/test_phx_dpcd: tests/test_phx_dpcd.cpp src/phxcommon/PhxDpcd.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES) $< -o $@

$(TEST_BIN_DIR)/test_phx_hardware_ops: tests/test_phx_hardware_ops.cpp src/phxcommon/PhxHardwareOps.h src/phxcommon/PhxMmioWindow.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES) $< -o $@

$(TEST_BIN_DIR)/test_phx_optional_engines: tests/test_phx_optional_engines.cpp src/phxcommon/PhxOptionalEngineModel.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES) $< -o $@

$(TEST_BIN_DIR)/test_phx_offline_matrix: tests/test_phx_offline_matrix.cpp src/phxcommon/PhxCoreModel.h src/phxcommon/PhxPresent.h src/phxcommon/PhxMode.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES) $< -o $@

$(TEST_BIN_DIR)/test_phx_surface_tracker: tests/test_phx_surface_tracker.cpp src/phxcommon/PhxSurfaceTracker.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES) $< -o $@

$(TEST_BIN_DIR)/test_phx_host_transfer_range: tests/test_phx_host_transfer_range.cpp src/phxcommon/PhxHostTransferRange.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES) $< -o $@

$(TEST_BIN_DIR)/test_phx_gpu_queue: tests/test_phx_gpu_queue.cpp src/phxbringup/PhxGpuQueue.h | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES) $< -o $@

$(TEST_BIN_DIR)/test_phx_vram_registry: tests/test_phx_vram_registry.cpp src/phxbringup/PhxVramRegistry.h src/phxbringup/PhxRange.h | $(TEST_BIN_DIR)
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

$(TEST_BIN_DIR)/test_phx_vcn: src/amd/rdna3_ip_discovery.cpp src/amd/phx_vcn_profile.cpp tests/test_phx_vcn.cpp src/phxbringup/PhxVcnEngine.h $(wildcard src/phxvideo/*.h) | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES) $(filter %.cpp,$^) -o $@

$(TEST_BIN_DIR)/test_r3n_abi: src/uapi/r3n_user_client.cpp src/winsys/radv_r3n_winsys.cpp tests/test_r3n_abi.cpp | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES) $^ -o $@

test: $(TESTS) test-panel-timing
	tools/phxctl/manifest.sh self-test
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
	python3 tests/test_phxboot_profiles.py
	python3 tests/test_surface_wait_contract.py
	python3 tests/test_render_encoding_failure.py
	python3 tests/test_render_load_failure.py
	python3 tests/test_format_view_clear.py
	python3 tests/test_render_surface_clear.py
	python3 tests/test_scanout_dump.py
	python3 tests/test_phxctl_cli.py
	python3 tests/test_profile_manifest.py
	python3 tests/test_nmx_start.py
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

.PHONY: test-offline
test-offline:
	@mkdir -p build
	@if ! make test > build/offline-test.log 2>&1; then cat build/offline-test.log; exit 1; fi
	@build/tests/test_phx_offline_matrix --matrix > build/phx-profile-mode-scenario-matrix.txt
	@python3 tools/phxctl/offline-report.py build/offline-test.log build/phx-profile-mode-scenario-matrix.txt > build/offline-report.md
	@cat build/offline-report.md


vcnprobe: | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES) src/amd/rdna3_ip_discovery.cpp src/amd/phx_vcn_profile.cpp tools/vcnprobe/vcnprobe.cpp -o build/vcnprobe
