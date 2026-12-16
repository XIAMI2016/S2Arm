# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# native-test-wide_canvas：宽画布规则（hle_nvn.c 安卓直连宽屏，nvn_wide.h 纯函数）：宽屏不开时每条规则原样返回，开时 1920 放到屏幕宽、视频帧不放大
NATIVE_TEST_OWN += wide_canvas
$(BUILD)/tests/t_wide_canvas: graphics/nvn/tests/t_wide_canvas.c graphics/nvn/gfx/nvn/nvn_tex.c graphics/nvn/gfx/nvn/nvn_wide.h graphics/nvn/gfx/nvn/nvn_tex.h graphics/nvn/gfx/nvn/include/nvn.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -Igraphics/nvn/gfx/nvn -o $@ graphics/nvn/tests/t_wide_canvas.c graphics/nvn/gfx/nvn/nvn_tex.c
.PHONY: native-test-wide_canvas
native-test-wide_canvas: $(BUILD)/tests/t_wide_canvas
	$(BUILD)/tests/t_wide_canvas
TEST_TARGETS += native-test-wide_canvas
