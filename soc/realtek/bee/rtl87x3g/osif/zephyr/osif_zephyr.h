#ifndef _OSIF_ZEPHYR_H_
#define _OSIF_ZEPHYR_H_

#ifdef __cplusplus
extern "C" {
#endif

void os_zephyr_patch_init(void);
/* Register heap_psram0 / heap_psram1 into the multi-heap as RAM_TYPE_PSRAM0 /
 * RAM_TYPE_PSRAM1. Call it once after the psram has been powered up, then
 * os_mem_alloc(OS_MEM_TYPE_PSRAM0/1, ...) allocates from the psram.
 *
 * Each heap needs its own devicetree memory-region node (heap_psram0 /
 * heap_psram1); the two are checked separately and a missing node is reported at
 * runtime, leaving only that one RAM_TYPE unavailable.
 */
void psram_heap_init(void);

#define ACTIVE 1
#define NOT_ACTIVE 0

typedef enum
{
    SCHEDULER_SUSPENDED = 0,
    SCHEDULER_NOT_STARTED = 1,
    SCHEDULER_RUNNING = 2
} SCHEDULER_STATE;

#define CONFIG_ZEPHYR_PRI_MAX 6

struct task_signal {
    struct k_poll_signal *poll_signal;
    struct k_poll_event  *poll_event;
    int32_t            signal_results;
};

typedef enum {
  TimerOnce               = 0,          /* /< One-shot timer. */
  TimerPeriodic           = 1           /* /< Repeating timer. */
} TimerType;

struct osif_timer {
    struct k_timer ztimer; 
    TimerType type;
    uint32_t interval_ms;
    uint32_t timer_id;
    uint32_t status;
	const char *name;
};

struct osif_task {
    struct k_thread zthread; 
    struct k_poll_signal poll_signal;
    struct k_poll_event  poll_event;
    int32_t signal_results;
    void *stack_start;
	const char *name;
};

typedef void (*pend_func_t)(void *para1, uint32_t para2);
struct pend_call
{
    pend_func_t pend_func;
    void *para1;
    uint32_t para2;
};


#ifdef __cplusplus
}
#endif

#endif /* _OSIF_ZEPHYR_H_ */

