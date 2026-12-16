# native-test-snap_regions：即时存档映射对账（runtime/src/snapregions.h，D-CC27）：存档时扫地址窗口的可访问块，恢复后报快照时可读、现在不可读的块并按表重开（写跟踪管着的页照原样、空洞补零页）；负对照读漏开的页被信号杀
NATIVE_TEST_OWN += snap_regions
ifeq ($(S2A_UNAME),Darwin)
.PHONY: native-test-snap_regions
native-test-snap_regions:
	@mkdir -p $(BUILD)/tests
	$(CC) $(CFLAGS) -o $(BUILD)/tests/t_snap_regions runtime/tests/t_snap_regions.c
	$(BUILD)/tests/t_snap_regions
TEST_TARGETS += native-test-snap_regions
endif
