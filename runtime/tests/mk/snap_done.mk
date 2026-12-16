# native-test-snap_done：即时存档清单「完整」标记新旧键（runtime/src/snapshot.c man_done / snap_complete，12-11）。从生产源文件原样截取几个函数编进来
NATIVE_TEST_OWN += snap_done
.PHONY: native-test-snap_done
native-test-snap_done:
	@mkdir -p $(BUILD)/tests/snap_done
	awk '/^static FILE \*open_in\(const char \*dir, const char \*name, const char \*mode\) \{/{print; next} /^#define SNAP_DONE_KEY /{print; next} /^static void man_done\(/{print; next} /^static int man_get\(const char \*dir, const char \*key, char \*out, size_t n\);/{if (!pr++) print; next} /^static int snap_complete\(/{print; next} /^static int man_get\(const char \*dir, const char \*key, char \*out, size_t n\) \{/{f=1} f{print} f&&/^}/{f=0}' runtime/src/snapshot.c > $(BUILD)/tests/snap_done/snap_done_ext.c
	@grep -q '^static int snap_complete(' $(BUILD)/tests/snap_done/snap_done_ext.c || { echo "✗ t_snap_done：snapshot.c 里没有 snap_complete"; exit 1; }
	$(CC) $(CFLAGS) -I$(BUILD)/tests/snap_done -o $(BUILD)/tests/t_snap_done runtime/tests/t_snap_done.c
	$(BUILD)/tests/t_snap_done
TEST_TARGETS += native-test-snap_done
