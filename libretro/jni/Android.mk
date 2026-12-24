LOCAL_PATH := $(call my-dir)

ROOT_DIR     := $(LOCAL_PATH)/../..
LIBRETRO_DIR := $(ROOT_DIR)/libretro
INCFLAGS     := -I$(ROOT_DIR)/GLideN64/src/GLideNHQ/inc

# Reset flags that the common makefile doesn't properly handle
platform     := android
COREFLAGS    :=
COREASMFLAGS :=
CORELDLIBS   :=
DYNAFLAGS    :=
GLES         :=
GLFLAGS      :=
HAVE_NEON    :=
SOURCES_C    :=
SOURCES_CXX  :=
SOURCES_ASM  :=
SOURCES_NASM :=
ANDROID      := 1
AWK          ?= awk
STRINGS      ?= $(NDK_ROOT)/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-strings
TR           ?= tr
HAVE_PARALLEL_RSP ?= 0
HAVE_PARALLEL_RDP ?= 0
# angrylion is not part of Joey64 (its old MAME licence is non-commercial): never built.
HAVE_THR_AL       := 0
LLE               ?= 0
LOCAL_SHORT_COMMANDS := true
WITH_DYNAREC :=

ifeq ($(TARGET_ARCH_ABI),armeabi-v7a)
  WITH_DYNAREC := arm
  HAVE_NEON := 1
  LLE = 1
  HAVE_PARALLEL_RSP = 1
  HAVE_PARALLEL_RDP = 1
else ifeq ($(TARGET_ARCH_ABI),arm64-v8a)
  WITH_DYNAREC := aarch64
  HAVE_NEON := 1
  CRC_ARMV8 := 1
  LLE = 1
  HAVE_PARALLEL_RSP = 1
  HAVE_PARALLEL_RDP = 1
else ifeq ($(TARGET_ARCH_ABI),x86)
  WITH_DYNAREC := x86
  COREASMFLAGS := -f elf -d ELF_TYPE -DPIC
  COREFLAGS := -fPIC
else ifeq ($(TARGET_ARCH_ABI),x86_64)
  WITH_DYNAREC := x86_64
endif

ifeq ($(GLES3),1)
  GLLIB := -lGLESv3
else
  GLES  := 1
  GLLIB := -lGLESv2
endif

include $(ROOT_DIR)/Makefile.common

AWK_DEST_DIR    := $(NDK_APP_OUT)/local/$(TARGET_ARCH_ABI)/asm_defines
ASM_DEFINES_NASM := $(AWK_DEST_DIR)/asm_defines_nasm.h
ASM_DEFINES_GAS  := $(AWK_DEST_DIR)/asm_defines_gas.h

COREFLAGS += -D__LIBRETRO__ -DOS_ANDROID -DUSE_FILE32API -DM64P_PLUGIN_API -DM64P_CORE_PROTOTYPES -D_ENDUSER_RELEASE -DSINC_LOWER_QUALITY -DMUPENPLUSAPI -DTXFILTER_LIB -D__VEC4_OPT $(INCFLAGS) $(GLFLAGS) $(DYNAFLAGS) -DANDROID -DEGL_EGLEXT_PROTOTYPES -DHAVE_POSIX_MEMALIGN=1

ifeq ($(LLE), 1)
   COREFLAGS += -DHAVE_LLE
endif

ifeq ($(HAVE_PARALLEL_RSP), 1)
   COREFLAGS += -DHAVE_MMAP=1
endif

# arMLEt's task-level native graphics path (beebono; mupen64plus-rsp-armlet/, env N64_RSP_NATIVE=1 with N64_RSP_BJIT=1; off in
# the core unless set, Joey64 sets both on every GPU): arm64 only. PRSP_NATIVE / PRSP_RDP_DEFER compile parallel-RSP's hooks for it in (inert until arMLEt turns them on);
# they change CPUState, so every file that sees parallel-RSP's headers gets them (the vu_inline library below too).
JOEY64_ARMLET :=
ifeq ($(TARGET_ARCH_ABI),arm64-v8a)
ifeq ($(HAVE_PARALLEL_RSP),1)
  JOEY64_ARMLET := 1
  CXXFLAGS  += -DPRSP_NATIVE -DPRSP_RDP_DEFER
  COREFLAGS += -DJOEY64_ARMLET
endif
endif
# Interpolation (the app's Settings > Video, off by default; mupen64plus-rsp-armlet/src/interp_trace.c and interp_gen.c, video rdp.cpp):
# in every build with arMLEt. It runs only when the app or the environment turns it on. INTERP_TRACE=0 builds without any of it.
INTERP_TRACE ?= 1
ifeq ($(INTERP_TRACE)$(JOEY64_ARMLET),11)
  COREFLAGS += -DJOEY64_INTERP_TRACE
endif
# development: JOEY64_NO_NATIVE_NEON=1 builds parallel-RSP's vector multiplies through SSE2NEON (RSP_NO_NATIVE_NEON), to check 502d881 against arMLEt's verify
ifeq ($(JOEY64_NO_NATIVE_NEON),1)
  CXXFLAGS  += -DRSP_NO_NATIVE_NEON
endif

GIT_VERSION := " $(shell git rev-parse --short HEAD || echo unknown)"
ifneq ($(GIT_VERSION)," unknown")
  COREFLAGS += -DGIT_VERSION=\"$(GIT_VERSION)\"
endif

include $(CLEAR_VARS)

# parallel-RSP rsp/vu_inline.cpp (beebono's aarch64 JIT work, used with N64_RSP_BJIT=1): the VU op bodies the JIT copies
# into its own code. The copied code must not touch any integer register the JIT keeps live, so every one of them is fixed
# for that file (x0-x8, x16, x17 stay free; x19 holds CPUState, read with one mov since clang cannot fix x19), and it
# must stay out of LTO (the bodies are machine code that is read at run time and copied, not called). ndk-build has no
# per-file flags, so it is a static library of its own.
PRSP_VU_INLINE_SRC := $(filter %/rsp/vu_inline.cpp,$(SOURCES_CXX))
SOURCES_CXX        := $(filter-out %/rsp/vu_inline.cpp,$(SOURCES_CXX))
PRSP_VU_INLINE_LIB :=
ifneq ($(PRSP_VU_INLINE_SRC),)
ifeq ($(TARGET_ARCH_ABI),arm64-v8a)
  PRSP_VU_INLINE_LIB := prsp_vu_inline
  include $(CLEAR_VARS)
  LOCAL_MODULE         := prsp_vu_inline
  LOCAL_SRC_FILES      := $(PRSP_VU_INLINE_SRC)
  LOCAL_CPPFLAGS       := -std=gnu++11 $(CXXFLAGS) $(COREFLAGS) -fno-lto -fno-stack-protector \
                          -ffixed-x9 -ffixed-x10 -ffixed-x11 -ffixed-x12 -ffixed-x13 -ffixed-x14 -ffixed-x15 -ffixed-x18 \
                          -ffixed-x20 -ffixed-x21 -ffixed-x22 -ffixed-x23 -ffixed-x24 -ffixed-x25 -ffixed-x26 -ffixed-x27 -ffixed-x28
  ifeq ($(CRC_ARMV8),1)
    LOCAL_CPPFLAGS     += -march=armv8-a+crc
  endif
  LOCAL_CPP_FEATURES   := exceptions
  LOCAL_ARM_MODE       := arm
  LOCAL_ARM_NEON       := true
  include $(BUILD_STATIC_LIBRARY)
endif
endif

# foir (mupen64plus-video-paraLLEl/foir, GPL-3.0-or-later): the CPU RDP behind N64_RDP_CPUCOPY. Its own flags
# (gnu11, wrapping, no strict aliasing, hidden names, every global renamed foir_*), so a static library of its own.
FOIR_LIB :=
ifeq ($(TARGET_ARCH_ABI),arm64-v8a)
  FOIR_LIB := foir
  FOIR_DIR := $(ROOT_DIR)/mupen64plus-video-paraLLEl/foir
  include $(CLEAR_VARS)
  LOCAL_MODULE         := foir
  LOCAL_SRC_FILES      := $(addprefix $(FOIR_DIR)/,config.c log.c parser.c setup.c raster.c mt.c stats.c overdraw.c tmem.c \
                          kernels_scalar.c kernels_tex.c kernels_neon.c kneon_comb.c kneon_blend.c kneon_mem.c kneon_tex.c \
                          spec.c vi.c vi_filter.c cpucopy.c)
  LOCAL_C_INCLUDES     := $(FOIR_DIR)
  LOCAL_CFLAGS         := -O3 -fwrapv -fno-strict-aliasing -fvisibility=hidden -DFOIR_NEON=1 -DNDEBUG -DMT_SPIN_US=$(or $(FOIR_SPIN_US),50) \
                          -include $(FOIR_DIR)/rename-foir.h -Wno-unused-parameter -Wno-sign-compare
  LOCAL_CONLYFLAGS     := -std=gnu11
  LOCAL_ARM_MODE       := arm
  LOCAL_ARM_NEON       := true
  include $(BUILD_STATIC_LIBRARY)
endif

# arMLEt (see JOEY64_ARMLET above) as a static library of its own: its include paths must not reach the rest of the core
# (rsp-hle's memory.h / common.h / audio.h would shadow other headers for C++, so rsp-hle's src is on the C path only), and
# it is linked whole: its ucode tables and routines register themselves in linker sections nothing else refers to.
# M64P_CORE_PROTOTYPES is taken back out: config.c looks the Config* functions up into pointers of its own (as a plugin does).
# Hidden visibility: link.T exports joey64_*, and arMLEt's entry points (joey64_armlet_*) are for parallel.cpp only.
ARMLET_DIR := $(ROOT_DIR)/mupen64plus-rsp-armlet
ARMLET_LIB :=
ifeq ($(JOEY64_ARMLET),1)
  ARMLET_LIB := armlet
  include $(CLEAR_VARS)
  LOCAL_MODULE         := armlet
  LOCAL_SRC_FILES      := $(wildcard $(ARMLET_DIR)/src/*.c) $(wildcard $(ARMLET_DIR)/src/hle/*.c) \
                          $(wildcard $(ARMLET_DIR)/src/hle/*.cpp) $(wildcard $(ARMLET_DIR)/src/native/*.c)
  LOCAL_C_INCLUDES     := $(ARMLET_DIR)/src $(RSPDIR_PARALLEL) $(CORE_DIR)/src/api
  LOCAL_CFLAGS         := $(CFLAGS) $(COREFLAGS) -UM64P_CORE_PROTOTYPES -fvisibility=hidden -DARMLET_NATIVE -DARMLET_RDP_DEFER -Wall -Wextra -Wno-unused-parameter
  LOCAL_CONLYFLAGS     := -std=gnu11 -I$(RSPDIR)/src
  LOCAL_CPPFLAGS       := -std=gnu++14 $(CXXFLAGS) $(COREFLAGS) -Wno-missing-field-initializers -Wno-empty-body
  ifeq ($(CRC_ARMV8),1)
    LOCAL_CFLAGS       += -march=armv8-a+crc
  endif
  LOCAL_CPP_FEATURES   := exceptions
  LOCAL_ARM_MODE       := arm
  LOCAL_ARM_NEON       := true
  include $(BUILD_STATIC_LIBRARY)
endif

include $(CLEAR_VARS)
LOCAL_MODULE           := retro
LOCAL_SRC_FILES        := $(SOURCES_CXX) $(SOURCES_C) $(SOURCES_ASM) $(SOURCES_NASM)
LOCAL_C_INCLUDES       := $(AWK_DEST_DIR)
LOCAL_ASMFLAGS         := $(COREASMFLAGS) -I$(AWK_DEST_DIR)/
LOCAL_CPPFLAGS         := -std=gnu++11 $(CXXFLAGS) $(COREFLAGS)
ifeq ($(CRC_ARMV8),1)
  LOCAL_CPPFLAGS       += -march=armv8-a+crc
endif
LOCAL_CFLAGS           := $(CFLAGS) $(COREFLAGS)
LOCAL_LDFLAGS          := -Wl,-version-script=$(LIBRETRO_DIR)/link.T
# 16 KB page alignment: Google Play rejects 4 KB-aligned native libraries for apps targeting Android 15+ (and 16 KB-page
# devices can't load them). NDK 27 still links at 4 KB by default.
LOCAL_LDFLAGS          += -Wl,-z,max-page-size=16384
# Experiments: extra compile/link flags from the command line, e.g. N64_XFLAGS="-flto=thin"
# N64_XLDFLAGS="-flto=thin" (appended to C++ flags too, so a -march here wins over CRC_ARMV8's)
LOCAL_CFLAGS           += $(N64_XFLAGS)
LOCAL_CPPFLAGS         += $(N64_XFLAGS)
LOCAL_LDFLAGS          += $(N64_XLDFLAGS)
LOCAL_LDLIBS           := -llog -lEGL $(GLLIB) $(CORELDLIBS)
LOCAL_STATIC_LIBRARIES := $(PRSP_VU_INLINE_LIB) $(FOIR_LIB)
LOCAL_WHOLE_STATIC_LIBRARIES := $(ARMLET_LIB)
ifeq ($(JOEY64_ARMLET),1)
  # arMLEt's tables are found through __start_/__stop_ only; lld's --gc-sections would drop them (start-stop-gc is its default)
  LOCAL_LDFLAGS        += -Wl,-z,nostart-stop-gc
endif
LOCAL_CPP_FEATURES     := exceptions
LOCAL_ARM_MODE         := arm
LOCAL_ARM_NEON         := true
LOCAL_CONLYFLAGS       := -std=gnu11

include $(BUILD_SHARED_LIBRARY)

# Use the core's NDK-compiled object so offsets match its ABI and flags.
ASM_DEFINES_OBJ := $(LOCAL_OBJS_DIR)/$(call get-object-name,$(CORE_DIR)/src/asm_defines/asm_defines.c)

$(ASM_DEFINES_NASM): $(ASM_DEFINES_OBJ) $(CORE_DIR)/tools/gen_asm_defines.awk
	@mkdir -p $(dir $@)
	$(STRINGS) "$<" | $(TR) -d '\r' | $(AWK) \
		-v dest_dir="$(dir $@)" \
		-f $(CORE_DIR)/tools/gen_asm_defines.awk

$(ASM_DEFINES_GAS): $(ASM_DEFINES_NASM)

$(foreach src,$(SOURCES_ASM),$(eval $(LOCAL_OBJS_DIR)/$(call get-object-name,$(src)) : $(ASM_DEFINES_GAS)))
$(foreach src,$(SOURCES_NASM),$(eval $(LOCAL_OBJS_DIR)/$(call get-object-name,$(src)) : $(ASM_DEFINES_NASM)))
