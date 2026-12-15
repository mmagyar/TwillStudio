#include "qemu-plugin.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

QEMU_PLUGIN_EXPORT int qemu_plugin_version = QEMU_PLUGIN_VERSION;

static uint64_t g_count;
static uint64_t g_start;
static uint64_t g_end;
static uint64_t g_stop;
static int stopped;
static char g_out[4096];

static void on_insn(unsigned int vcpu_index, void *userdata) {
  (void)vcpu_index;
  (void)userdata;
  if (!stopped) g_count++;
}

static void stop_count(unsigned int vcpu_index, void *userdata) {
  (void)vcpu_index;
  (void)userdata;
  stopped = 1;
}

static void on_translate(qemu_plugin_id_t id, struct qemu_plugin_tb *tb) {
  (void)id;
  const size_t count = qemu_plugin_tb_n_insns(tb);
  for (size_t i = 0; i < count; ++i) {
    struct qemu_plugin_insn *insn = qemu_plugin_tb_get_insn(tb, i);
    const uint64_t address = qemu_plugin_insn_vaddr(insn);
    if (g_stop && address == g_stop)
      qemu_plugin_register_vcpu_insn_exec_cb(insn, stop_count, QEMU_PLUGIN_CB_NO_REGS, NULL);
    if (address >= g_start && address < g_end)
      qemu_plugin_register_vcpu_insn_exec_cb(insn, on_insn, QEMU_PLUGIN_CB_NO_REGS, NULL);
  }
}

static void plugin_exit(qemu_plugin_id_t id, void *userdata) {
  (void)id;
  (void)userdata;
  if (!g_out[0] || (g_stop && !stopped)) return;
  FILE *file = fopen(g_out, "w");
  if (!file) return;
  fprintf(file, "%llu\n", (unsigned long long)g_count);
  fclose(file);
}

QEMU_PLUGIN_EXPORT int qemu_plugin_install(qemu_plugin_id_t id, const qemu_info_t *info, int argc, char **argv) {
  (void)info;
  for (int i = 0; i < argc; ++i) {
    if (strncmp(argv[i], "start=", 6) == 0) g_start = strtoull(argv[i] + 6, NULL, 0);
    else if (strncmp(argv[i], "end=", 4) == 0) g_end = strtoull(argv[i] + 4, NULL, 0);
    else if (strncmp(argv[i], "stop=", 5) == 0) g_stop = strtoull(argv[i] + 5, NULL, 0);
    else if (strncmp(argv[i], "out=", 4) == 0) snprintf(g_out, sizeof g_out, "%s", argv[i] + 4);
  }
  qemu_plugin_register_vcpu_tb_trans_cb(id, on_translate);
  qemu_plugin_register_atexit_cb(id, plugin_exit, NULL);
  return 0;
}
