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
        $(TEST_BIN_DIR)/test_radv_bo_handle_dup

.PHONY: all test clean kext fixtures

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

$(TEST_BIN_DIR)/test_r3n_abi: src/uapi/r3n_user_client.cpp src/winsys/radv_r3n_winsys.cpp tests/test_r3n_abi.cpp | $(TEST_BIN_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES) $^ -o $@

# radv-darwin BO handle returned twice (mesa-patches-phoenix/0008): the shim's bos[] table
# against a fake kext with PhxBringup's exact lowest-free-slot scan and a park hook inside
# BO_FREE. Self-contained (no Mesa checkout), CPU only. The suite build asserts the FIXED
# order (clear-then-free + dup-branch free) under ASan+UBSan; -tsan runs the same body
# under TSan; -before asserts the unpatched order reproduces the TOCTOU and the kernel BO leak.
BO_DUP_TEST = tests/test_radv_darwin_bo_handle_dup.c
BO_DUP_SAN_FLAGS = -O1 -g -Wall -Wextra -Werror -fno-omit-frame-pointer -fno-sanitize-recover=all
$(TEST_BIN_DIR)/test_radv_bo_handle_dup: $(BO_DUP_TEST) | $(TEST_BIN_DIR)
	$(CC) -std=gnu11 $(BO_DUP_SAN_FLAGS) -fsanitize=address,undefined -DBO_TABLE_EXPECT_PATCHED=1 $< -o $@

.PHONY: test-radv-bo-handle-dup test-radv-bo-handle-dup-tsan test-radv-bo-handle-dup-before
test-radv-bo-handle-dup: $(TEST_BIN_DIR)/test_radv_bo_handle_dup
	$(TEST_BIN_DIR)/test_radv_bo_handle_dup

test-radv-bo-handle-dup-tsan:
	@mkdir -p $(TEST_BIN_DIR)
	$(CC) -std=gnu11 $(BO_DUP_SAN_FLAGS) -fsanitize=thread -DBO_TABLE_EXPECT_PATCHED=1 \
	    $(BO_DUP_TEST) -o $(TEST_BIN_DIR)/test_radv_bo_handle_dup_tsan
	$(TEST_BIN_DIR)/test_radv_bo_handle_dup_tsan

# The before-half: the same test compiled in the unpatched order must reproduce the dup,
# the -EIO and the orphaned kernel BO (deterministically in test 1/2, under load in test 3).
test-radv-bo-handle-dup-before:
	@mkdir -p $(TEST_BIN_DIR)
	$(CC) -std=gnu11 $(BO_DUP_SAN_FLAGS) -fsanitize=address,undefined -DBO_TABLE_EXPECT_PATCHED=0 \
	    $(BO_DUP_TEST) -o $(TEST_BIN_DIR)/test_radv_bo_handle_dup_before
	$(TEST_BIN_DIR)/test_radv_bo_handle_dup_before 2>$(TEST_BIN_DIR)/radv_bo_handle_dup_before.stderr
	@grep -q "kext returned BO handle .* twice" $(TEST_BIN_DIR)/radv_bo_handle_dup_before.stderr && \
	    echo "counterexample: unpatched order prints 'kext returned BO handle N twice' (expected)"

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
