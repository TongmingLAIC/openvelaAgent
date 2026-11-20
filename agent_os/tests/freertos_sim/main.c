/*
 * Copyright (C) 2026 Xiaomi Corporation
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/* Runs the llm_route and proto_adapter cmocka suites inside a FreeRTOS
 * task on the POSIX simulator, with the components built against the
 * FreeRTOS OSAL backend. Exit code = total failed tests. */

#include "FreeRTOS.h"
#include "task.h"

#include <stdio.h>
#include <stdlib.h>

int llm_route_test_main(int argc, char* argv[]);
int proto_adapter_test_main(int argc, char* argv[]);

static int s_failed;

void vAssertCalled(const char* file, int line)
{
    fprintf(stderr, "configASSERT failed at %s:%d\n", file, line);
    abort();
}

void vApplicationGetIdleTaskMemory(StaticTask_t** tcb, StackType_t** stack,
                                   configSTACK_DEPTH_TYPE* depth)
{
    static StaticTask_t s_tcb;
    static StackType_t s_stack[configMINIMAL_STACK_SIZE];
    *tcb = &s_tcb;
    *stack = s_stack;
    *depth = configMINIMAL_STACK_SIZE;
}

void vApplicationGetTimerTaskMemory(StaticTask_t** tcb, StackType_t** stack,
                                    configSTACK_DEPTH_TYPE* depth)
{
    static StaticTask_t s_tcb;
    static StackType_t s_stack[configTIMER_TASK_STACK_DEPTH];
    *tcb = &s_tcb;
    *stack = s_stack;
    *depth = configTIMER_TASK_STACK_DEPTH;
}

static void test_task(void* arg)
{
    (void)arg;
    char* argv[] = { "freertos_sim", NULL };
    printf("== llm_route on FreeRTOS %s\n", tskKERNEL_VERSION_NUMBER);
    s_failed += llm_route_test_main(1, argv);
    printf("== proto_adapter on FreeRTOS\n");
    s_failed += proto_adapter_test_main(1, argv);
    printf("== total failed: %d\n", s_failed);
    fflush(stdout);
    exit(s_failed);
}

int main(void)
{
    xTaskCreate(test_task, "tests", 64 * 1024, NULL, tskIDLE_PRIORITY + 2,
                NULL);
    vTaskStartScheduler();
    return 1;
}
