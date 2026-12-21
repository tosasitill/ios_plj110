# SPDX-License-Identifier: MIT
# Host (Linux) build of the NativeMetal V2 AIR -> NIR -> Mali v14 compiler.
# Links against the static archives of a Mesa meson build dir (see README.md).

MESA_SRC   ?= /root/ref/mesa
MESA_BUILD ?= $(MESA_SRC)/build-plj110
BUILD      ?= build

CXX      ?= g++
CC       ?= gcc
CXXSTD   := -std=c++20
OPT      ?= -O2 -g
WARN     := -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers

MESA_DEFS := -DNM_AIR_HAS_MESA=1 -DHAVE_FUNC_ATTRIBUTE_PACKED=1 -DMESA_DEBUG=0 -DHAVE_PTHREAD=1 \
             -DHAVE_STRUCT_TIMESPEC=1 -DHAVE_ENDIAN_H=1 -D__STDC_CONSTANT_MACROS -D__STDC_FORMAT_MACROS \
             -D__STDC_LIMIT_MACROS -DUSE_GCC_ATOMIC_BUILTINS -D_GNU_SOURCE

MESA_INC := -isystem $(MESA_SRC)/include -isystem $(MESA_SRC)/src -isystem $(MESA_BUILD)/src \
            -isystem $(MESA_SRC)/src/compiler -isystem $(MESA_BUILD)/src/compiler \
            -isystem $(MESA_SRC)/src/compiler/nir -isystem $(MESA_BUILD)/src/compiler/nir \
            -isystem $(MESA_SRC)/src/util -isystem $(MESA_BUILD)/src/util \
            -isystem $(MESA_SRC)/src/panfrost -isystem $(MESA_SRC)/src/panfrost/compiler \
            -isystem $(MESA_BUILD)/src/panfrost/compiler -isystem $(MESA_SRC)/src/panfrost/compiler/bifrost \
            -isystem $(MESA_BUILD)/src/panfrost/compiler/bifrost -isystem $(MESA_SRC)/src/panfrost/compiler/bifrost/valhall \
            -isystem $(MESA_BUILD)/src/panfrost/compiler/bifrost/valhall -isystem $(MESA_SRC)/src/panfrost/model

INC := -Iinclude -Iair-to-nir/include -Iair-to-nir/src $(MESA_INC)
CXXFLAGS += $(CXXSTD) $(OPT) $(WARN) -fPIC $(MESA_DEFS) $(INC)
CFLAGS   += -std=c11 $(OPT) -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers -Wno-override-init -fPIC $(MESA_DEFS) $(INC)

MB := $(MESA_BUILD)/src
MESA_LIBS := \
  $(MB)/panfrost/compiler/libpanfrost_compiler.a \
  $(MB)/panfrost/compiler/bifrost/libpanfrost_bifrost.a \
  $(MB)/panfrost/compiler/midgard/libpanfrost_midgard.a \
  $(MB)/panfrost/compiler/bifrost/valhall/libpanfrost_valhall_disasm.a \
  $(MB)/panfrost/compiler/bifrost/libpanfrost_bifrost_disasm.a \
  $(MB)/panfrost/compiler/midgard/libpanfrost_midgard_disasm.a \
  $(MB)/panfrost/model/libpanfrost_model_lib.a \
  $(MB)/panfrost/shared/libpanfrost_shared.a \
  $(MB)/compiler/nir/libnir.a \
  $(MB)/compiler/libcompiler.a \
  $(MB)/util/libmesa_util.a \
  $(MB)/util/libmesa_util_simd.a \
  $(MB)/c11/impl/libmesa_util_c11.a \
  $(MB)/util/blake3/libblake3.a
SYS_LIBS := -lz -lm -lpthread -ldl

LIB_SRCS := \
  air-to-nir/src/bitcode_reader.cpp \
  air-to-nir/src/mtlb_parser.cpp \
  air-to-nir/src/air_metadata.cpp \
  air-to-nir/src/air_to_nir.cpp \
  air-to-nir/src/mali_target.cpp \
  air-to-nir/src/pan_pipeline.cpp \
  air-to-nir/src/air_to_nir_cabi.cpp \
  air-to-nir/src/plj110nm_cache.cpp \
  air-to-nir/src/plj110nm_meta.cpp \
  air-to-nir/src/plj110nm_compiler.cpp

LIB_C_SRCS := air-to-nir/src/mali_nir_passes.c air-to-nir/src/mali_meta.c

LIB_OBJS := $(patsubst %.cpp,$(BUILD)/%.o,$(LIB_SRCS)) $(patsubst %.c,$(BUILD)/%.o,$(LIB_C_SRCS))
LIB      := $(BUILD)/libplj110nm_compiler.a

TESTS := $(BUILD)/test_plj110nm_unit $(BUILD)/test_plj110nm_cache $(BUILD)/test_plj110nm_capi $(BUILD)/test_imageblock_scratch $(BUILD)/test_visible_function_table
TOOLS := $(BUILD)/plj110nm_compile $(BUILD)/plj110nm_seedpack

all: $(LIB) $(TESTS) $(TOOLS)

$(BUILD)/%.o: %.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -MMD -MP -c $< -o $@

$(BUILD)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -MMD -MP -c $< -o $@

$(LIB): $(LIB_OBJS)
	@rm -f $@
	ar rcs $@ $^

LINK = $(CXX) $(CXXSTD) $(OPT) -o $@ $^ -Wl,--start-group $(MESA_LIBS) -Wl,--end-group $(SYS_LIBS)

$(BUILD)/test_plj110nm_unit: $(BUILD)/tests/test_plj110nm_unit.o $(LIB)
	$(LINK)
$(BUILD)/test_plj110nm_cache: $(BUILD)/tests/test_plj110nm_cache.o $(LIB)
	$(LINK)
$(BUILD)/test_plj110nm_capi: $(BUILD)/tests/test_plj110nm_capi.o $(LIB)
	$(LINK)
$(BUILD)/test_imageblock_scratch: $(BUILD)/tests/test_imageblock_scratch.o $(LIB)
	$(LINK)
$(BUILD)/test_visible_function_table: $(BUILD)/tests/test_visible_function_table.o $(LIB)
	$(LINK)
$(BUILD)/plj110nm_seedpack: $(BUILD)/tools/plj110nm_seedpack.o $(LIB)
	$(LINK)
$(BUILD)/plj110nm_compile: $(BUILD)/tools/plj110nm_compile.o $(LIB)
	$(LINK)

$(BUILD)/smoke: $(BUILD)/tests/smoke.o $(LIB)
	$(LINK)

print-libs:
	@echo $(MESA_LIBS)

print-cxxflags:
	@echo $(CXXFLAGS)

clean:
	rm -rf $(BUILD)

.PHONY: all clean print-libs print-cxxflags
-include $(LIB_OBJS:.o=.d) $(wildcard $(BUILD)/tests/*.d $(BUILD)/tools/*.d)
