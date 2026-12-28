CFLAGS = -gdwarf-4 -g -O1 -fno-omit-frame-pointer
CXXFLAGS = -std=gnu++20 -g -fPIC
ROOT = ../..
INCLUDES = -I$(ROOT) -I$(ROOT)/src -I$(ROOT)/src/core -I$(ROOT)/src/core/engine \
           -I$(ROOT)/src/core/state -I$(ROOT)/src/core/syscall -I$(ROOT)/src/subsys \
           -I$(ROOT)/src/subsys/fs -I$(ROOT)/src/subsys/net -I$(ROOT)/src/subsys/sync \
           -I$(ROOT)/src/utils -I$(ROOT)/src/ui -I$(ROOT)/src/ui/cli \
           -I$(ROOT)/third_party -I$(ROOT)/third_party/cereal/include

.PHONY: all clean

all: test plugin.so choose.so

test: test.c
	$(CC) $(CFLAGS) $< -o $@

plugin.so: plugin.cpp
	$(CXX) $(CXXFLAGS) -shared -DNP=1 $(INCLUDES) $< -o $@

choose.so: choose.cpp
	$(CXX) $(CXXFLAGS) -shared -DNP=1 $(INCLUDES) $< -o $@

clean:
	rm -f test plugin.so choose.so
