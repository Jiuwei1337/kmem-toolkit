CXX := /opt/android-ndk/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android34-clang++
STRIP := /opt/android-ndk/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-strip
CXXFLAGS := -std=c++17 -O2 -Wall -Wextra -Werror -pthread -I..
LDFLAGS := -static-libstdc++ -pthread -lz

HELPER_SRCS := kmem_cli.cpp \
               ../common/mem_backend.cpp \
               ../engine/scanner.cpp \
               ../engine/freezer.cpp \
               ../script/table_parser.cpp \
               ../ceserver/ce_server.cpp

HELPER_HDRS := ../common/mem_backend.h \
               ../common/enc_spec.h \
               ../engine/scanner.h \
               ../engine/freezer.h \
               ../script/table_parser.h \
               ../ceserver/ce_server.h \
               ../driver/kmem_drv.h

all: kmem_helper test_mem_target

kmem_helper: $(HELPER_SRCS) $(HELPER_HDRS)
	$(CXX) $(CXXFLAGS) $(HELPER_SRCS) $(LDFLAGS) -o kmem_helper
	$(STRIP) --strip-unneeded kmem_helper

test_mem_target: test_mem_target.cpp
	$(CXX) $(CXXFLAGS) test_mem_target.cpp -static-libstdc++ -pthread -o test_mem_target
	$(STRIP) --strip-unneeded test_mem_target

clean:
	rm -f kmem_helper test_mem_target
