DPU_DIR := dpu
HOST_DIR := host
BUILDDIR ?= bin
NR_DPUS ?= 1
NR_TASKLETS ?= 1
TRANSFER ?= PARALLEL
BATCH_SIZE ?= 32
PRINT ?= 0
ZONE_MB ?= 1

define conf_filename
	${BUILDDIR}/.NR_DPUS_$(1)_NR_TASKLETS_$(2)_TRANSFER_$(3)_PRINT_$(4)_ZONE_$(5).conf
endef
CONF := $(call conf_filename,${NR_DPUS},${NR_TASKLETS},${TRANSFER},${PRINT},${ZONE_MB})

HOST_TARGET := ${BUILDDIR}/host_code
DPU_TARGET := ${BUILDDIR}/dpu_code

COMMON_INCLUDES := support

HOST_SOURCES := $(wildcard ${HOST_DIR}/*.cpp)
DPU_SOURCES  := $(wildcard ${DPU_DIR}/*.c)

COMMON_HEADERS := $(wildcard ${COMMON_INCLUDES}/*.h)
HOST_HEADERS   := $(wildcard ${HOST_DIR}/*.h)
DPU_HEADERS    := $(wildcard ${DPU_DIR}/*.h)

.PHONY: all clean test

__dirs := $(shell mkdir -p ${BUILDDIR})

COMMON_FLAGS := -Wall -Wextra -g -I${COMMON_INCLUDES}

HOST_FLAGS := ${COMMON_FLAGS} -std=c++17 -O3 `dpu-pkg-config --cflags --libs dpu` -DNR_TASKLETS=${NR_TASKLETS} -DNR_DPUS=${NR_DPUS} -DCOMPACT_CLUSTER_MAX=${BATCH_SIZE} -DPRINT=${PRINT} -D${TRANSFER} -DZONE_MB=${ZONE_MB}
DPU_FLAGS := ${COMMON_FLAGS} -O3 -funroll-loops -DNR_TASKLETS=${NR_TASKLETS} -DPRINT=${PRINT} -D${TRANSFER} -DZONE_MB=${ZONE_MB}

all: ${HOST_TARGET} ${DPU_TARGET}

${CONF}:
	$(RM) $(call conf_filename,*,*)
	touch ${CONF}

${HOST_TARGET}: ${HOST_SOURCES} ${HOST_HEADERS} ${COMMON_HEADERS} ${CONF}
	$(CXX) -o $@ ${HOST_SOURCES} ${HOST_FLAGS}

${DPU_TARGET}: ${DPU_SOURCES} ${DPU_HEADERS} ${COMMON_HEADERS} ${CONF}
	dpu-upmem-dpurte-clang ${DPU_FLAGS} -o $@ ${DPU_SOURCES}

clean:
	$(RM) -r $(BUILDDIR)

test: all
	./${HOST_TARGET}
