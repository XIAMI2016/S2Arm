# native-test-nvn_tex_pre：跨局首用贴图双指纹验证预算预上传（rp_tex_pre.inc）宿主单测。
NATIVE_TEST_OWN += nvn_tex_pre
.PHONY: native-test-nvn_tex_pre
native-test-nvn_tex_pre:
	@mkdir -p $(BUILD)/tests
	$(CC) $(CFLAGS) -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Wno-unused-parameter -Werror -iquote $(NVN_REPLAY_DIR) -iquote graphics/nvn/gfx/tex -I. -Igraphics/nvn/gfx/nvn -Igraphics/nvn/gfx/nvn/include -Igraphics/nvn/gfx/tex -I$(NVN_REPLAY_DIR) \
	  -o $(BUILD)/tests/t_nvn_tex_pre graphics/nvn/tests/t_nvn_tex_pre.c graphics/nvn/tests/nvn_clear_view_unused.c $(NVN_REPLAY_CORE) $(NVN_REPLAY_WEAK) -lpthread -lm
	timeout 30 $(BUILD)/tests/t_nvn_tex_pre
TEST_TARGETS += native-test-nvn_tex_pre
