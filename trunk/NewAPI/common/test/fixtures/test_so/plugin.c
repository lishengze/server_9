// fixtures/test_so/plugin.c
//
// 极简 .so，给 lib_loader 测试用：
//   - plugin_get_version()  返回 0x010203
//   - plugin_increment(x)   返回 x + 1
//   - plugin_get_state()    返回全局状态指针
//   - plugin_set_state(v)   设置全局状态
//
#include <stdint.h>
#include <stdlib.h>

static int g_state = 0;

int plugin_get_version(void) {
    return 0x010203;
}

int plugin_increment(int x) {
    return x + 1;
}

int* plugin_get_state(void) {
    return &g_state;
}

void plugin_set_state(int v) {
    g_state = v;
}