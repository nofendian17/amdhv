# Top-level build. Run on the Hackintosh (needs Xcode command line tools).
#
#   make test        host-side unit tests, works on any OS with a C compiler
#   make coverage    gcov-instrumented tests, data under build/cov/gcov
#   make tools       build all three tools (or one: make amdhv-probe)
#   make kext        build/AMDHV.kext   (see kext/Makefile)
#   make all         tools + kext
#   make clean

BUILD := build
CC    ?= cc
CXX   ?= c++

# Sanitizer runtimes are linked through an absolute rpath that is baked in at
# link time. When the CLT/Xcode compiler changes, old binaries can no longer
# find its runtime, so record the toolchain and rebuild on a change.
TOOLCHAIN_STAMP := $(BUILD)/.toolchain

WARNINGS := -Wall -Wextra -Werror
CXXSTD   := -std=c++17
SANITIZE := -fsanitize=address,undefined -g

# Host tests include kext headers directly; keep the short #include names working after the move into groups.
SRC_DIRS := $(shell find kext/Source -type d | sort)
TEST_INC := $(addprefix -I,$(SRC_DIRS))

COV := $(BUILD)/cov

FORCE:

.PHONY: all test tools kext clean coverage amdhv-info amd-info amdhv-smoke amdhv-smoke amdhv-probe amdhv-probe FORCE

all: tools kext

$(BUILD):
	mkdir -p $(BUILD)

# Only update the stamp's timestamp when the compiler identity actually changes,
# so an unchanged toolchain does not trigger a rebuild on every `make` run.
$(TOOLCHAIN_STAMP): FORCE | $(BUILD)
	@{ printf 'CC: %s\n' '$(CC)'; $(CC) --version; \
	   printf 'CXX: %s\n' '$(CXX)'; $(CXX) --version; } > $@.tmp 2>&1
	@if cmp -s $@.tmp $@; then rm $@.tmp; else mv $@.tmp $@; fi

# Each host test is one binary; this list is the single source of truth.
# `make test` builds every binary, then runs all of them.
TESTS := host_test vmcb_layout npt_test vmx_map_test vmcs_state_test fpu_state_test \
         msr_map_test slots_test run_deadline_test asid_test tlb_policy_test \
         sleep_policy_test clean_bits_test space_pool_test hv_support_decode_test \
         tsc_offset_test apic_test apic_mmio_test hv_api_constants_test hv_kext_abi_test \
         ion_test exitinfo_test vm_target_policy_test rip_advance_test \
         cpuid_policy_test lazy_lookup_test stats_test run_field_layout_test tsc_aux_policy_test
TEST_BINS := $(addprefix $(BUILD)/,$(TESTS))

# Sanitizers cover the allocator/rollback and layout tests; fpu_state_test also
# needs AVX2. These flags are part of each test's contract, not global defaults.
$(BUILD)/npt_test $(BUILD)/vmx_map_test $(BUILD)/vmcs_state_test \
$(BUILD)/msr_map_test $(BUILD)/slots_test $(BUILD)/apic_test \
$(BUILD)/hv_api_constants_test $(BUILD)/rip_advance_test: TEST_FLAGS := $(SANITIZE)
$(BUILD)/fpu_state_test: TEST_FLAGS := -mavx2 $(SANITIZE)

test: $(TEST_BINS)
	@set -e; for t in $(TEST_BINS); do echo $$t; $$t; done

$(TEST_BINS): Makefile $(TOOLCHAIN_STAMP)

$(BUILD)/host_test: tests/host_test.c | $(BUILD)
	$(CC) $(WARNINGS) $(TEST_INC) -MMD -MP -o $@ $<

$(BUILD)/%: tests/%.cpp | $(BUILD)
	$(CXX) $(CXXSTD) $(WARNINGS) $(TEST_INC) $(TEST_FLAGS) -MMD -MP -o $@ $<

# Headers are the tests' real input; recompile a binary when one it includes changes.
-include $(TEST_BINS:=.d)

# Instrumented host tests. gcov is run once per binary into its own directory:
# without that, headers shared by several tests overwrite each other's .gcov files.
coverage: | $(BUILD)
	@rm -rf $(COV) && mkdir -p $(COV)/gcov
	@set -e; for t in $(TESTS); do \
	  case $$t in \
	    host_test)       $(CC) $(WARNINGS) $(TEST_INC) --coverage -o $(COV)/$$t tests/$$t.c ;; \
	    fpu_state_test)  $(CXX) $(CXXSTD) $(TEST_INC) -mavx2 --coverage -o $(COV)/$$t tests/$$t.cpp ;; \
	    *)               $(CXX) $(CXXSTD) $(TEST_INC) --coverage -o $(COV)/$$t tests/$$t.cpp ;; \
	  esac; \
	  $(COV)/$$t >/dev/null; \
	  gcov -p -b $(COV)/$$t-$$t.gcda >/dev/null 2>&1; \
	  mkdir -p $(COV)/gcov/$$t-$$t; \
	  mv ./*.gcov $(COV)/gcov/$$t-$$t/ 2>/dev/null || true; \
	done
	@echo "Coverage data: $(COV)/gcov"

# Each tool is its own target so a single one can be rebuilt while debugging.
TOOL_CFLAGS := -arch x86_64 -Wall -Wextra -O2
HV_CFLAGS   := $(TOOL_CFLAGS) -Wno-nullability-completeness
ENTITLEMENTS := tools/amdhv-smoke/hypervisor.entitlements

tools: amdhv-info amdhv-smoke amdhv-probe

amdhv-info amdhv-smoke amdhv-probe: $(TOOLCHAIN_STAMP)

amdhv-info: | $(BUILD)
	$(CC) $(TOOL_CFLAGS) -o $(BUILD)/amdhv-info tools/amdhv-info/main.c \
		-framework IOKit -framework CoreFoundation

amdhv-smoke: | $(BUILD)
	$(CC) $(HV_CFLAGS) -o $(BUILD)/amdhv-smoke tools/amdhv-smoke/main.c -framework Hypervisor
	codesign -s - --force --entitlements $(ENTITLEMENTS) $(BUILD)/amdhv-smoke

amdhv-probe: | $(BUILD)
	$(CC) $(HV_CFLAGS) -o $(BUILD)/amdhv-probe tools/amdhv-probe/main.c -framework Hypervisor
	codesign -s - --force --entitlements $(ENTITLEMENTS) $(BUILD)/amdhv-probe

kext:
	$(MAKE) -C kext

clean:
	rm -rf $(BUILD)
