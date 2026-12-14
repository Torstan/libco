#
# Tencent is pleased to support the open source community by making Libco available.
# 
# Copyright (C) 2014 THL A29 Limited, a Tencent company. All rights reserved.
# 
# Licensed under the Apache License, Version 2.0 (the "License"); 
# you may not use this file except in compliance with the License. 
# You may obtain a copy of the License at
# 
#   http://www.apache.org/licenses/LICENSE-2.0
# 
# Unless required by applicable law or agreed to in writing, 
# software distributed under the License is distributed on an "AS IS" BASIS, 
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied. 
# See the License for the specific language governing permissions and 
# limitations under the License.
#


COMM_MAKE = 1
COMM_ECHO = 1
version=0.5
v=debug
include co.mk

########## options ##########
CFLAGS += -g -fno-strict-aliasing -O2 --std=c++17 -Wall -Werror \
	-pipe -D_REENTRANT -fPIC

LINKS += -g -L./lib -lcolib $(PLATFORM_LIBS)

COLIB_OBJS=internal/poll.o internal/io_backend.o co_cond.o thread_worker.o internal/context.o co_routine.o co_hook_sys_call.o

ifeq ($(USE_UCONTEXT),0)
COLIB_OBJS += internal/coctx_swap.o internal/coctx.o
endif

ASAN_OPTIONS ?= halt_on_error=1:abort_on_error=0:detect_stack_use_after_return=0
UBSAN_OPTIONS ?= print_stacktrace=1:halt_on_error=1
TSAN_OPTIONS ?= halt_on_error=1:abort_on_error=0

all: colib examples tests

.PHONY: all colib examples tests check risk-check risk-diagnose clean dist \
	configure build format lint test \
	build-asan test-asan build-ubsan test-ubsan build-tsan test-tsan test-sanitizers

configure:
	cmake -S . -B build -DCMAKE_BUILD_TYPE=RelWithDebInfo -DCMAKE_EXPORT_COMPILE_COMMANDS=ON

build: configure
	cmake --build build -j

format:
	bash scripts/lint.sh format

lint: build
	bash scripts/lint.sh all build

test: build
	cd build && ctest --output-on-failure
	bash scripts/lint.sh all build

build-asan:
	cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=RelWithDebInfo -DLIBCO_SANITIZER=asan
	cmake --build build-asan -j

test-asan: build-asan
	cd build-asan && ASAN_OPTIONS="$(ASAN_OPTIONS)" ctest --output-on-failure

build-ubsan:
	cmake -S . -B build-ubsan -DCMAKE_BUILD_TYPE=RelWithDebInfo -DLIBCO_SANITIZER=ubsan
	cmake --build build-ubsan -j

test-ubsan: build-ubsan
	cd build-ubsan && UBSAN_OPTIONS="$(UBSAN_OPTIONS)" ctest --output-on-failure

build-tsan:
	cmake -S . -B build-tsan -DCMAKE_BUILD_TYPE=RelWithDebInfo -DLIBCO_SANITIZER=tsan
	cmake --build build-tsan -j

test-tsan: build-tsan
	cd build-tsan && TSAN_OPTIONS="$(TSAN_OPTIONS)" ctest --output-on-failure

test-sanitizers: test-asan test-ubsan test-tsan

examples: libcolib.a
	$(MAKE) -C example
tests: libcolib.a
	$(MAKE) -C test

check: tests
	$(MAKE) -C test check

risk-check:
	$(MAKE) -C test risk-check

risk-diagnose:
	$(MAKE) -C test risk-diagnose

colib:libcolib.a libcolib.so

libcolib.a: $(COLIB_OBJS)
	$(ARSTATICLIB)
libcolib.so: $(COLIB_OBJS)
	$(BUILDSHARELIB)

dist: clean libco-$(version).src.tar.gz

libco-$(version).src.tar.gz:
	@find . -type f | grep -v CVS | grep -v .svn | sed s:^./:libco-$(version)/: > MANIFEST
	@(cd ..; ln -s libco_pub libco-$(version))
	(cd ..; tar cvf - `cat libco_pub/MANIFEST` | gzip > libco_pub/libco-$(version).src.tar.gz)
	@(cd ..; rm libco-$(version))

clean:
	$(CLEAN) *.o internal/*.o
	rm -fr MANIFEST lib solib libco-$(version).src.tar.gz libco-$(version) \
		build build-asan build-ubsan build-asan-ubsan build-tsan
	$(MAKE) -C example clean
	$(MAKE) -C test clean
