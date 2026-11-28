/************************************************************************
 * Includes
 ************************************************************************/
#include "cfe_psp.h"

#include "iodriver_impl.h"
#include "iodriver_analog_io.h"

#include "FreeRTOS.h"
#include "task.h"
#include "FreeRTOSConfig.h"

/********************************************************************
 * Local Defines
 ********************************************************************/
#define FREERTOS_SYSMON_AGGREGATE_SUBSYS   0
#define FREERTOS_SYSMON_CPULOAD_SUBSYS     1
#define FREERTOS_SYSMON_AGGR_CPULOAD_SUBCH 0
#define FREERTOS_SYSMON_SAMPLE_DELAY       1000

/* Used for freertos v11.03 */
#if defined(configNUMBER_OF_CORES)
#define FREERTOS_SYSMON_MAX_CPUS           configNUMBER_OF_CORES
#else
#define FREERTOS_SYSMON_MAX_CPUS           1
#endif

#define FREERTOS_SYSMON_STACK_SIZE         2048
#define FREERTOS_SYSMON_TASK_PRIORITY     ( tskIDLE_PRIORITY + 5 )
#define FREERTOS_SYSMON_MAX_SCALE          100
#define FREERTOS_SYSMON_TASK_NAME          "freertos_sysmon"

/* Room for all OSAL tasks plus the pure FreeRTOS ones */
#ifndef OS_MAX_TASKS
#define OS_MAX_TASKS                       32
#endif
#define FREERTOS_SYSMON_TASK_STATUS_SIZE   (OS_MAX_TASKS + 10)

#ifndef UNUSED_ARGUMENT
#define UNUSED_ARGUMENT(x) (void)(x)
#endif


/********************************************************************
 * Local Type Definitions
 ********************************************************************/
typedef struct freertos_sysmon_cpuload_core
{
    uint32_t                   idle_last_uptime;  /* run time counter of this core's idle task at the last sample */
    CFE_PSP_IODriver_AdcCode_t avg_load;          /* load of this core's idle task slot, ADC coded */

} freertos_sysmon_cpuload_core_t;

typedef struct freertos_sysmon_cpuload_state
{
    volatile bool is_running;
    volatile bool should_run;
    TaskHandle_t  task_id;

    uint32_t                       last_run_time;  /* total run time counter at the last sample */
    CFE_PSP_IODriver_AdcCode_t     avg_load;       /* average of all cores, ADC coded */
    freertos_sysmon_cpuload_core_t core[FREERTOS_SYSMON_MAX_CPUS];

} freertos_sysmon_cpuload_state_t;

typedef struct freertos_sysmon_state
{
    uint32_t                        local_module_id;
    freertos_sysmon_cpuload_state_t cpu_load;

} freertos_sysmon_state_t;

/********************************************************************
 * Local Function Prototypes
 ********************************************************************/
static void    freertos_sysmon_Init(uint32_t local_module_id);
static int32_t freertos_sysmon_Start(freertos_sysmon_cpuload_state_t* state);
static int32_t freertos_sysmon_Stop(freertos_sysmon_cpuload_state_t* state);

int32_t freertos_sysmon_aggregate_dispatch(uint32_t CommandCode, uint16_t Subchannel, CFE_PSP_IODriver_Arg_t Arg);
int32_t freertos_sysmon_calc_aggregate_cpu(freertos_sysmon_cpuload_state_t *state, CFE_PSP_IODriver_AdcCode_t *Val);

/* Function that starts up freertos_sysmon driver. */
int32_t freertos_sysmon_DevCmd(uint32_t CommandCode, uint16_t SubsystemId, uint16_t SubchannelId,
                               CFE_PSP_IODriver_Arg_t Arg);

/********************************************************************
 * Global Data
 ********************************************************************/
/* freertos_sysmon device command that is called by iodriver to start up freertos_sysmon */
CFE_PSP_IODriver_API_t freertos_sysmon_DevApi = {.DeviceCommand = freertos_sysmon_DevCmd};

CFE_PSP_MODULE_DECLARE_IODEVICEDRIVER(freertos_sysmon);

freertos_sysmon_state_t freertos_sysmon_global;

static TaskStatus_t freertos_sysmon_task_status[FREERTOS_SYSMON_TASK_STATUS_SIZE];

static const char *freertos_sysmon_subsystem_names[]  = {"aggregate", "per-cpu", NULL};
static const char *freertos_sysmon_subchannel_names[] = {"cpu-load", NULL};

/***********************************************************************
 * Global Functions
 ********************************************************************/
void freertos_sysmon_Init(uint32_t local_module_id)
{
    memset(&freertos_sysmon_global, 0, sizeof(freertos_sysmon_global));

    freertos_sysmon_global.local_module_id = local_module_id;
}

static TaskHandle_t freertos_sysmon_idle_task_handle(BaseType_t index)
{
#if defined(configNUMBER_OF_CORES) && (configNUMBER_OF_CORES > 1)
    return xTaskGetIdleTaskHandleForCore(index);
#else
    UNUSED_ARGUMENT(index);
    return xTaskGetIdleTaskHandle();
#endif
}

/*
** Mimic ADC so that "analogio" API can be used with out modification. API assumes 24 bits.
** First calculate out of 0x1000 and then duplicate it to expand to 24 bits. Doing this prevents
** an overflow. The load has a "real" resolution of 12 bits.
*/
static CFE_PSP_IODriver_AdcCode_t freertos_sysmon_load_to_adc(uint32_t load_percent)
{
    CFE_PSP_IODriver_AdcCode_t code;

    code = (0x1000 * load_percent) / FREERTOS_SYSMON_MAX_SCALE;
    code |= (code << 12);

    return code;
}

void freertos_sysmon_update_state(freertos_sysmon_cpuload_state_t *state)
{
    UBaseType_t                 task_count;
    configRUN_TIME_COUNTER_TYPE total_run_time = 0;
    uint32_t                    total_elapsed;
    uint32_t                    load_sum = 0;
    BaseType_t                  cpu;
    UBaseType_t                 i;

    task_count = uxTaskGetSystemState(freertos_sysmon_task_status, FREERTOS_SYSMON_TASK_STATUS_SIZE,
                                      &total_run_time);
    if (task_count == 0)
    {
        PSP_DEBUG("Task status array too small (%u tasks)\n", (unsigned int)uxTaskGetNumberOfTasks());
        return;
    }

    total_elapsed = (uint32_t)total_run_time - state->last_run_time;

    for (cpu = 0; cpu < (BaseType_t)FREERTOS_SYSMON_MAX_CPUS; cpu++)
    {
        freertos_sysmon_cpuload_core_t *core = &state->core[cpu];
        TaskHandle_t idle_handle  = freertos_sysmon_idle_task_handle(cpu);
        uint32_t     idle_uptime  = core->idle_last_uptime;
        uint32_t     idle_elapsed;
        uint32_t     idle_percent = 0;
        uint32_t     load;

        for (i = 0; i < task_count; i++)
        {
            if (freertos_sysmon_task_status[i].xHandle == idle_handle)
            {
                idle_uptime = (uint32_t)freertos_sysmon_task_status[i].ulRunTimeCounter;
                break;
            }
        }

        idle_elapsed = idle_uptime - core->idle_last_uptime;

        if (total_elapsed > 0)
        {
            idle_percent = (uint32_t)(((uint64_t)idle_elapsed * 100) / total_elapsed);
        }
        /* The counter of an idle task that is running at the snapshot lags a little */
        if (idle_percent > FREERTOS_SYSMON_MAX_SCALE)
        {
            idle_percent = FREERTOS_SYSMON_MAX_SCALE;
        }
        load = FREERTOS_SYSMON_MAX_SCALE - idle_percent;

        PSP_DEBUG("Core %u: IDLE Percent: %u, Ticks Elapsed: %u, Idle Ticks: %u\n",
                  (unsigned int)cpu,
                  (unsigned int)idle_percent,
                  (unsigned int)total_elapsed,
                  (unsigned int)idle_elapsed);

        core->avg_load         = freertos_sysmon_load_to_adc(load);
        core->idle_last_uptime = idle_uptime;
        load_sum += load;
    }

    state->avg_load      = freertos_sysmon_load_to_adc(load_sum / FREERTOS_SYSMON_MAX_CPUS);
    state->last_run_time = (uint32_t)total_run_time;
}

void freertos_sysmon_Task(void *pvParameters)
{
    UNUSED_ARGUMENT(pvParameters);

    freertos_sysmon_cpuload_state_t* state = &freertos_sysmon_global.cpu_load;

    while (state->should_run)
    {
        OS_TaskDelay(FREERTOS_SYSMON_SAMPLE_DELAY);
        freertos_sysmon_update_state(state);
    }

    /* The task ends itself; Stop() waits for is_running to clear. */
    state->task_id    = NULL;
    state->is_running = false;

    vTaskDelete(NULL);
}

int32_t freertos_sysmon_Start(freertos_sysmon_cpuload_state_t* state)
{
    int32_t StatusCode;
    BaseType_t xReturned;

    if (state->is_running)
    {
        /* Already running, nothing to do */
        StatusCode = CFE_PSP_SUCCESS;
    }
    else
    {
        memset(state, 0, sizeof(*state));
        StatusCode = CFE_PSP_ERROR;

        state->should_run = true;

        xReturned = xTaskCreate(
            freertos_sysmon_Task,                             /* Function that implements the task. */
            FREERTOS_SYSMON_TASK_NAME,                        /* Text name for the task. */
            FREERTOS_SYSMON_STACK_SIZE / sizeof(StackType_t), /* Stack size in words, not in bytes*/
            NULL,                                             /* Parameter passed into the task. */
            FREERTOS_SYSMON_TASK_PRIORITY,                    /* Priority at which the task is created*/
            &state->task_id);                                 /* Pass the created task's handle. */

        if (xReturned == pdPASS)
        {
            state->should_run = true;
            state->is_running = true;

            StatusCode = CFE_PSP_SUCCESS;
        }
        else
        {
            OS_printf("CFE_PSP(FREERTOS_SYSMON): Failed to create monitor task.\n");

            state->is_running = false;
            state->should_run = false;

            StatusCode = CFE_PSP_ERROR;
        }
    }

    return StatusCode;
}

int32_t freertos_sysmon_Stop(freertos_sysmon_cpuload_state_t* state)
{
    if (state->is_running)
    {
        OS_printf("CFE_PSP(FREERTOS_SYSMON): Stop Monitoring\n");
        uint32_t waited_ms = 0;

        /* Ask the task to leave its loop. It clears is_running and deletes itself,
         * so Start() cannot create a second task while the old one is still alive.
         * Wait at most one sample period plus a margin. */
        state->should_run = false;

        while (state->is_running && waited_ms < (FREERTOS_SYSMON_SAMPLE_DELAY + 100))
        {
            OS_TaskDelay(10);
            waited_ms += 10;
        }
    }

    return CFE_PSP_SUCCESS;
}

int32_t freertos_sysmon_calc_aggregate_cpu(freertos_sysmon_cpuload_state_t *state, CFE_PSP_IODriver_AdcCode_t *Val)
{
    *Val = state->avg_load;   /* average of all cores */

    PSP_DEBUG("Aggregate CPU load=%08X\n", (unsigned int)*Val);

    return CFE_PSP_SUCCESS;
}

int32_t freertos_sysmon_aggregate_dispatch(uint32_t CommandCode, uint16_t Subchannel, CFE_PSP_IODriver_Arg_t Arg)
{
    int32_t StatusCode;
    freertos_sysmon_cpuload_state_t *state;

    /* There is just one global cpuload object. */
    state = &freertos_sysmon_global.cpu_load;

    StatusCode = CFE_PSP_ERROR_NOT_IMPLEMENTED;

    switch (CommandCode)
    {
        case CFE_PSP_IODriver_NOOP:
        case CFE_PSP_IODriver_ANALOG_IO_NOOP:
            PSP_DEBUG("Noop\n");
            StatusCode = CFE_PSP_SUCCESS;
            break;
        case CFE_PSP_IODriver_SET_RUNNING:
        {
            if (Arg.U32)
            {
                StatusCode = freertos_sysmon_Start(state);
            }
            else
            {
                StatusCode = freertos_sysmon_Stop(state);
            }
            break;
        }
        case CFE_PSP_IODriver_GET_RUNNING:
        {
            StatusCode = state->is_running;
            break;
        }
        case CFE_PSP_IODriver_SET_CONFIGURATION:
        case CFE_PSP_IODriver_GET_CONFIGURATION:
        {
            /* Not implemented for now */
            break;
        }
        case CFE_PSP_IODriver_LOOKUP_SUBSYSTEM: /**< const char * argument, looks up name and returns positive
                                                    value for subsystem number, negative value for error */
        {
            uint16_t i;

            for (i = 0; freertos_sysmon_subsystem_names[i] != NULL; ++i)
            {
                if (strcmp(Arg.ConstStr, freertos_sysmon_subsystem_names[i]) == 0)
                {
                    StatusCode = i;
                    break;
                }
            }

            break;
        }
        case CFE_PSP_IODriver_LOOKUP_SUBCHANNEL: /**< const char * argument, looks up name and returns positive
                                                    value for channel number, negative value for error */
        {
            uint16_t i;

            for (i = 0; freertos_sysmon_subchannel_names[i] != NULL; ++i)
            {
                if (strcmp(Arg.ConstStr, freertos_sysmon_subchannel_names[i]) == 0)
                {
                    StatusCode = i;
                    break;
                }
            }

            break;
        }
        case CFE_PSP_IODriver_QUERY_DIRECTION:  /**< CFE_PSP_IODriver_Direction_t argument */
        {
            CFE_PSP_IODriver_Direction_t *DirPtr = (CFE_PSP_IODriver_Direction_t *)Arg.Vptr;

            if (DirPtr != NULL)
            {
                *DirPtr = CFE_PSP_IODriver_Direction_INPUT_ONLY;
                StatusCode = CFE_PSP_SUCCESS;
            }

            break;
        }
        case CFE_PSP_IODriver_ANALOG_IO_READ_CHANNELS:
        {
            CFE_PSP_IODriver_AnalogRdWr_t *RdWr = Arg.Vptr;

            if (RdWr->NumChannels == 1 && Subchannel == FREERTOS_SYSMON_AGGR_CPULOAD_SUBCH)
            {
                StatusCode = freertos_sysmon_calc_aggregate_cpu(state, RdWr->Samples);
            }

            break;
        }
        default:
            break;
    }

    return StatusCode;
}

int32_t freertos_sysmon_cpu_load_dispatch(uint32_t CommandCode, uint16_t Subchannel, CFE_PSP_IODriver_Arg_t Arg)
{
    int32_t                          StatusCode;
    freertos_sysmon_cpuload_state_t* state;

    /* There is just one global cpuload object */
    state = &freertos_sysmon_global.cpu_load;
    StatusCode = CFE_PSP_ERROR_NOT_IMPLEMENTED;

    switch(CommandCode)
    {
        case CFE_PSP_IODriver_NOOP:
        case CFE_PSP_IODriver_ANALOG_IO_NOOP:
        {
            StatusCode = CFE_PSP_SUCCESS;
            break;
        }
        case CFE_PSP_IODriver_ANALOG_IO_READ_CHANNELS:
        {
            CFE_PSP_IODriver_AnalogRdWr_t *RdWr = Arg.Vptr;
            uint32_t                       ch;

            if (Subchannel < FREERTOS_SYSMON_MAX_CPUS && (Subchannel + RdWr->NumChannels) <= FREERTOS_SYSMON_MAX_CPUS)
            {
                for (ch = Subchannel; ch < (Subchannel + RdWr->NumChannels); ++ch)
                {
                    RdWr->Samples[ch - Subchannel] = state->core[ch].avg_load;
                }

                StatusCode = CFE_PSP_SUCCESS;
            }
            else
            {
                StatusCode = CFE_PSP_ERROR;
            }
            break;
        }
        default:
            break;
    }

    return StatusCode;
}

/* ~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~ */
/*    freertos_sysmon_DevCmd()                               */
/* ~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~ */
/**
 * \brief Main entry point for API.
 *
 * This function is called through iodriver to invoke the freertos_sysmon module.
 *
 * \par Assumptions, External Events, and Notes:
 *          None
 *
 * \param[in] CommandCode  The CFE_PSP_IODriver_xxx command.
 * \param[in] SubsystemId  The monitor subsystem identifier
 * \param[in] SubchannelId The monitor subchannel identifier
 * \param[in] Arg          The arguments for the corresponding command.
 *
 * \returns Status code
 * \retval #CFE_PSP_SUCCESS if successful
 */
int32_t freertos_sysmon_DevCmd(uint32_t CommandCode, uint16_t SubsystemId, uint16_t SubchannelId,
    CFE_PSP_IODriver_Arg_t Arg)
{
    int32_t StatusCode;

    StatusCode = CFE_PSP_ERROR_NOT_IMPLEMENTED;
    switch (SubsystemId) {
        case FREERTOS_SYSMON_AGGREGATE_SUBSYS:
            StatusCode = freertos_sysmon_aggregate_dispatch(CommandCode, SubchannelId, Arg);
            break;
        case FREERTOS_SYSMON_CPULOAD_SUBSYS:
            StatusCode = freertos_sysmon_cpu_load_dispatch(CommandCode, SubchannelId, Arg);
            break;
        default:
            /* not implemented */
            break;
    }

    return StatusCode;
}
