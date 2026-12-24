#include "qemu-plugin.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

QEMU_PLUGIN_EXPORT int qemu_plugin_version = QEMU_PLUGIN_VERSION;

static uint64_t g_count;
static uint64_t g_start;
static uint64_t g_end;
static uint64_t g_begin;
static uint64_t g_stop;
static int stopped;
static char g_out[4096];

enum { MAX_GUARDS = 4 };
static uint64_t g_guard_start[MAX_GUARDS];
static uint64_t g_guard_end[MAX_GUARDS];
static int g_guards;
static uint64_t g_guard_reads;

static void on_read(unsigned int vcpu_index, qemu_plugin_meminfo_t info, uint64_t address, void *userdata) {
  (void)vcpu_index;
  (void)userdata;
  const uint64_t end = address + (1ull << qemu_plugin_mem_size_shift(info));
  for (int i = 0; i < g_guards; ++i)
    if (address < g_guard_end[i] && end > g_guard_start[i]) g_guard_reads++;
}

static void on_insn(unsigned int vcpu_index, void *userdata) {
  (void)vcpu_index;
  (void)userdata;
  if (!stopped) g_count++;
}

static void begin_count(unsigned int vcpu_index, void *userdata) {
  (void)vcpu_index;
  (void)userdata;
  g_count = 0;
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
    if (g_begin && address == g_begin)
      qemu_plugin_register_vcpu_insn_exec_cb(insn, begin_count, QEMU_PLUGIN_CB_NO_REGS, NULL);
    if (g_stop && address == g_stop)
      qemu_plugin_register_vcpu_insn_exec_cb(insn, stop_count, QEMU_PLUGIN_CB_NO_REGS, NULL);
    if (address >= g_start && address < g_end)
      qemu_plugin_register_vcpu_insn_exec_cb(insn, on_insn, QEMU_PLUGIN_CB_NO_REGS, NULL);
    if (g_guards)
      qemu_plugin_register_vcpu_mem_cb(insn, on_read, QEMU_PLUGIN_CB_NO_REGS, QEMU_PLUGIN_MEM_R, NULL);
  }
}

static void plugin_exit(qemu_plugin_id_t id, void *userdata) {
  (void)id;
  (void)userdata;
  if (!g_out[0] || (g_stop && !stopped)) return;
  FILE *file = fopen(g_out, "w");
  if (!file) return;
  fprintf(file, "%llu\n%llu\n", (unsigned long long)g_count, (unsigned long long)g_guard_reads);
  fclose(file);
}

QEMU_PLUGIN_EXPORT int qemu_plugin_install(qemu_plugin_id_t id, const qemu_info_t *info, int argc, char **argv) {
  (void)info;
  for (int i = 0; i < argc; ++i) {
    if (strncmp(argv[i], "start=", 6) == 0) g_start = strtoull(argv[i] + 6, NULL, 0);
    else if (strncmp(argv[i], "end=", 4) == 0) g_end = strtoull(argv[i] + 4, NULL, 0);
    else if (strncmp(argv[i], "begin=", 6) == 0) g_begin = strtoull(argv[i] + 6, NULL, 0);
    else if (strncmp(argv[i], "stop=", 5) == 0) g_stop = strtoull(argv[i] + 5, NULL, 0);
    else if (strncmp(argv[i], "guard=", 6) == 0 && g_guards < MAX_GUARDS) {
      char *next = NULL;
      g_guard_start[g_guards] = strtoull(argv[i] + 6, &next, 0);
      if (*next == ':') g_guard_end[g_guards++] = strtoull(next + 1, NULL, 0);
    }
    else if (strncmp(argv[i], "out=", 4) == 0)snprintf(g_out, sizeof g_out, "%s", argv[i] + 4);
  }
  qemu_plugin_register_vcpu_tb_trans_cb(id, on_translate);
  qemu_plugin_register_atexit_cb(id, plugin_exit, NULL);
  return 0;
}
