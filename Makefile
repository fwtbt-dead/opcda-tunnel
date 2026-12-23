# Windows 2000-compatible cross build for OPC DA Tunnel.
#
# Typical use on Debian/Ubuntu:
#   sudo apt-get install g++-mingw-w64-i686-win32 make python3
#   make
#
# On Windows use an MSYS2/Git Bash shell and a win32-thread i686 MinGW-w64
# toolchain (for example C:\tools\mingw32-win32\mingw32\bin in PATH):
#   mingw32-make PYTHON=python

PYTHON  ?= python3
CROSS   ?= i686-w64-mingw32-
CXX     := $(CROSS)g++
CC      := $(CROSS)gcc
WINDRES := $(CROSS)windres
DLLTOOL := $(CROSS)dlltool
AR      := $(CROSS)ar

BUILD   := build
OBJ     := $(BUILD)/obj
W2KLIB  := $(BUILD)/w2k-lib
W2K_STAMP := $(W2KLIB)/.stamp

# Optional override; when empty the import-library builder locates the
# toolchain's libmsvcrt.a next to dlltool automatically.
SYS_LIBDIR ?=
SYS_LIBDIR_ARG := $(if $(SYS_LIBDIR),--syslibdir "$(SYS_LIBDIR)")

COMMON_FLAGS := -O2 -DWIN32 -D_WIN32_WINNT=0x0500 -DWINVER=0x0500
CXXFLAGS     := $(COMMON_FLAGS) -std=c++98 -fno-exceptions -fno-rtti \
                -fno-asynchronous-unwind-tables
SETUP_CXXFLAGS := $(CXXFLAGS) -finput-charset=utf-8 -fexec-charset=cp1251
INCLUDES     := -ICommon -Ithird_party/lightopc/fake-inc -Ithird_party/lightopc \
                -Ithird_party/opc -Ithird_party/unilog
SETUP_INCLUDES := -ICommon -Ithird_party/opc

LDFLAGS     := -static -static-libgcc -static-libstdc++ \
               -Wl,--subsystem,console:5.00 -Wl,--wrap=GetThreadId \
               -L$(W2KLIB)
GUI_LDFLAGS := -mwindows -static -static-libgcc -static-libstdc++ \
               -Wl,--subsystem,windows:5.00 -Wl,--wrap=GetThreadId \
               -L$(W2KLIB)

LIBS     := -lole32 -loleaut32 -luuid -lws2_32 -ladvapi32
GUI_LIBS := -lcomctl32 $(LIBS) -lshell32 -luser32 -lgdi32

LIGHT_SRCS := $(filter-out third_party/lightopc/SAMPLE.cpp \
                third_party/lightopc/dllmain.c, \
                $(sort $(wildcard third_party/lightopc/*.c) \
                       $(wildcard third_party/lightopc/*.cpp)))
LIGHT_OBJS := $(foreach s,$(LIGHT_SRCS),$(OBJ)/lightopc_$(basename $(notdir $(s))).o)

UNILOG_NAMES := advini raserr reglog sockerr ssperr unilog
UNILOG_OBJS  := $(addprefix $(OBJ)/unilog_,$(addsuffix .o,$(UNILOG_NAMES)))

COMMON_OBJS := $(OBJ)/TunnelProtocol.o $(OBJ)/wrap_getthreadid.o \
               $(OBJ)/w2k_compat.o
IID_OBJS    := $(OBJ)/opcda_i.o $(OBJ)/opccomn_i.o

SERVER_OBJS := $(OBJ)/TunnelServer_main.o $(COMMON_OBJS) $(IID_OBJS)
CLIENT_OBJS := $(OBJ)/TunnelClient_main.o $(COMMON_OBJS) $(LIGHT_OBJS) \
               $(UNILOG_OBJS)
SETUP_OBJS  := $(OBJ)/TunnelSetup_main.o $(COMMON_OBJS) $(IID_OBJS) \
               $(OBJ)/TunnelSetup_res.o

EXES := $(BUILD)/TunnelServer.exe $(BUILD)/TunnelClient.exe \
        $(BUILD)/TunnelSetup.exe
W2K_LIBS := $(W2KLIB)/libkernel32.a $(W2KLIB)/libmsvcrt.a \
            $(W2KLIB)/libws2_32.a $(W2KLIB)/libadvapi32.a

.PHONY: all exes libs check clean

all: check

exes: $(EXES)

libs: $(W2K_STAMP)

$(W2K_STAMP): scripts/build_w2k_import_libs.py \
              compat/w2k/kernel32.def compat/w2k/msvcrt.def \
              compat/w2k/ws2_32.def compat/w2k/advapi32.def
	@mkdir -p $(W2KLIB)
	"$(PYTHON)" scripts/build_w2k_import_libs.py --dlltool "$(DLLTOOL)" \
		--ar "$(AR)" $(SYS_LIBDIR_ARG) --outdir "$(W2KLIB)"
	@touch $@

$(W2K_LIBS): $(W2K_STAMP)
	@test -f $@ || { echo "missing $@ (run: make libs)"; exit 1; }

$(OBJ):
	@mkdir -p $(OBJ)

$(BUILD):
	@mkdir -p $(BUILD)

$(OBJ)/TunnelProtocol.o: Common/TunnelProtocol.cpp | $(OBJ)
	$(CXX) $(CXXFLAGS) $(INCLUDES) -c $< -o $@

$(OBJ)/wrap_getthreadid.o: Common/wrap_getthreadid.cpp | $(OBJ)
	$(CXX) $(CXXFLAGS) $(INCLUDES) -c $< -o $@

$(OBJ)/w2k_compat.o: Common/w2k_compat.cpp | $(OBJ)
	$(CXX) $(CXXFLAGS) $(INCLUDES) -c $< -o $@

$(OBJ)/TunnelServer_main.o: TunnelServer/main.cpp | $(OBJ)
	$(CXX) $(CXXFLAGS) $(INCLUDES) -c $< -o $@

$(OBJ)/TunnelClient_main.o: TunnelClient/main.cpp | $(OBJ)
	$(CXX) $(CXXFLAGS) $(INCLUDES) -c $< -o $@

$(OBJ)/TunnelSetup_main.o: TunnelSetup/main.cpp | $(OBJ)
	$(CXX) $(SETUP_CXXFLAGS) $(SETUP_INCLUDES) -mwindows -ITunnelSetup -c $< -o $@

$(OBJ)/opcda_i.o: third_party/opc/opcda_i.c | $(OBJ)
	$(CC) $(COMMON_FLAGS) -Ithird_party/opc -x c -c $< -o $@

$(OBJ)/opccomn_i.o: third_party/opc/opccomn_i.c | $(OBJ)
	$(CC) $(COMMON_FLAGS) -Ithird_party/opc -x c -c $< -o $@

$(OBJ)/unilog_%.o: third_party/unilog/%.c | $(OBJ)
	$(CC) $(COMMON_FLAGS) $(INCLUDES) -x c -c $< -o $@

$(OBJ)/lightopc_%.o: third_party/lightopc/%.cpp | $(OBJ)
	$(CXX) $(CXXFLAGS) $(INCLUDES) -x c++ -c $< -o $@

$(OBJ)/lightopc_%.o: third_party/lightopc/%.c | $(OBJ)
	$(CXX) $(CXXFLAGS) $(INCLUDES) -x c++ -c $< -o $@

$(OBJ)/TunnelSetup_res.o: TunnelSetup/TunnelSetup.rc \
                          $(wildcard TunnelSetup/*.ico) | $(OBJ)
	$(WINDRES) --codepage=1251 -ITunnelSetup -i $< -O coff -o $@

$(BUILD)/TunnelServer.exe: $(SERVER_OBJS) $(W2K_LIBS) | $(BUILD)
	$(CXX) $(CXXFLAGS) $(LDFLAGS) $(SERVER_OBJS) $(LIBS) -o $@

$(BUILD)/TunnelClient.exe: $(CLIENT_OBJS) $(W2K_LIBS) | $(BUILD)
	$(CXX) $(CXXFLAGS) $(LDFLAGS) $(CLIENT_OBJS) $(LIBS) -o $@

$(BUILD)/TunnelSetup.exe: $(SETUP_OBJS) $(W2K_LIBS) | $(BUILD)
	$(CXX) $(GUI_LDFLAGS) $(SETUP_OBJS) $(GUI_LIBS) -o $@

check: $(EXES)
	"$(PYTHON)" scripts/check_w2k_compat.py $(EXES)

clean:
	rm -rf $(BUILD)
