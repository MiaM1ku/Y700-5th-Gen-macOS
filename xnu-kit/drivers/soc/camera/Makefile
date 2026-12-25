# SPDX-License-Identifier: BSD-2-Clause-Patent
# OUT is an external build directory.
CXX ?= c++
OUT ?= build
BOARD ?= ../../../boards/baldur/board.toml
CPPFLAGS += -I. -I$(OUT) -I../../common/rpmh -I../../common/include
CXXFLAGS += -std=c++20 -O2 -Wall -Wextra -Werror
HEADERS := $(wildcard *.h)
.PHONY: test
$(OUT)/BaldurCameraBoard.h: board-header.py $(BOARD)
	python3 board-header.py $(BOARD) $@
$(OUT)/camera_host: tests/camera_host.cpp $(HEADERS) $(OUT)/BaldurCameraBoard.h
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $< -o $@
test: $(OUT)/camera_host
	$(OUT)/camera_host
