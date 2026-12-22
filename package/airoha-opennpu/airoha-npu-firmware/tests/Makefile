# SPDX-License-Identifier: GPL-2.0-only OR MIT
HOSTCC ?= gcc
CFLAGS := -std=c11 -O2 -Wall -Wextra -Werror -DNPU_SCHED_HOST_TEST -DNPU_PPE_HOST_TEST \
          -I../include -I../../airoha-soc-specs/include
ALGO_SRC := ../src/algo_tunnel.c ../src/algo_sqm.c ../src/algo_dba.c \
            ../src/algo_m2u.c ../src/algo_wfo.c ../src/algo_dpi.c \
            ../src/algo_tr471.c ../src/algo_tcn.c ../src/npu_sched.c \
            ../src/npu_ppe_compat.c

all: test_algo

test_algo: test_algo.c $(ALGO_SRC) $(wildcard ../include/*.h) $(wildcard ../../airoha-soc-specs/include/wfo_*.h)
	$(HOSTCC) $(CFLAGS) test_algo.c $(ALGO_SRC) -o test_algo

run: test_algo
	./test_algo

clean:
	rm -f test_algo

.PHONY: all run clean
