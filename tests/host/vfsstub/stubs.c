/* What fs/vfs.c and fs/senfs_drv.c link against and their tests have no use for: each does nothing and gives
 * 0, which reads as "no", "done" or "none" at every call the tests reach. A test that needs one defines its own. No header is included on purpose. */
#define NOP(name) __attribute__((weak)) long name(void); long name(void) { return 0; }

NOP(sem_init) NOP(sem_wait) NOP(sem_pass) NOP(rmutex_lock) NOP(rmutex_unlock) NOP(kernel_lock_task) NOP(kernel_unlock)
NOP(task_nokill_enter) NOP(task_nokill_leave) NOP(task_prio_raise) NOP(task_prio_restore) NOP(task_mark_essential)
NOP(task_sleep) NOP(task_alive) NOP(lock_drop)
NOP(pagecache_changed) NOP(pagecache_close_idle) NOP(pagecache_close_idle_under) NOP(pagecache_error_mark_of) NOP(pagecache_executing)
NOP(pagecache_read) NOP(pagecache_resized) NOP(pagecache_serve) NOP(pagecache_stale) NOP(pagecache_trim)
NOP(pagecache_unmounted) NOP(pagecache_unnamed) NOP(pagecache_wrote)
NOP(pagecache_wb_closed) NOP(pagecache_wb_dirty) NOP(pagecache_wb_file) NOP(pagecache_wb_gone) NOP(pagecache_wb_prepare)
NOP(pagecache_wb_set) NOP(pagecache_wb_step) NOP(pagecache_wb_touch) NOP(pagecache_wb_volume)
__attribute__((weak)) long pagecache_wb_write(void); long pagecache_wb_write(void) { return -1; }    /* "not delayed" */
NOP(sysapp_parent) NOP(sysapp_protected) NOP(sysapp_writing) NOP(fsn_event) NOP(fsn_moved)
NOP(devfile_at) NOP(devfile_find) NOP(proc_count) NOP(proc_find) NOP(proc_generate) NOP(proc_name) NOP(proc_size)
NOP(shell_cmd_at) NOP(shell_find_cmd) NOP(rp_plain) NOP(rp_resolve) NOP(blk_read_bytes) NOP(heap_stats)
NOP(page_alloc) NOP(page_free) NOP(page_free_n) NOP(page_is_pool) NOP(setting_get_int) NOP(setting_get_str)

int fsn_watches;            /* data, not functions */
long tasks[1 << 17], console_tty[64], pkg_shipped[8];

/* The flush task's wait is a plain sleep, and the clock goes on by as much: every period commits */
static unsigned stub_ms;
__attribute__((weak)) long page_low_wait(int watch, unsigned ms);
long page_low_wait(int watch, unsigned ms) { (void)watch; stub_ms += ms; return ((long (*)(unsigned))(void *)task_sleep)(ms); }
__attribute__((weak)) unsigned millis(void);
unsigned millis(void) { return stub_ms; }
