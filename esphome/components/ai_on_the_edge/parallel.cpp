#include "parallel.h"

#ifdef ESP_PLATFORM
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#endif

namespace esphome::ai_on_the_edge {

#ifdef ESP_PLATFORM
namespace {
TaskHandle_t owner = nullptr;   // the task that may use the worker
TaskHandle_t worker = nullptr;  // on the other core
SemaphoreHandle_t done = nullptr;
void (*job_fn)(void *) = nullptr;
void *job_arg = nullptr;

void worker_loop(void *) {
  for (;;) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    job_fn(job_arg);
    xSemaphoreGive(done);
  }
}
}  // namespace

void parallel_start() {
  if (worker != nullptr || portNUM_PROCESSORS < 2)
    return;
  done = xSemaphoreCreateBinary();
  if (done == nullptr)
    return;
  const BaseType_t other = xPortGetCoreID() == 0 ? 1 : 0;
  if (xTaskCreatePinnedToCore(worker_loop, "aiote_core0", 2048, nullptr, uxTaskPriorityGet(nullptr), &worker, other) !=
      pdPASS) {
    vSemaphoreDelete(done);
    done = nullptr;
    worker = nullptr;
    return;
  }
  owner = xTaskGetCurrentTaskHandle();
}

void parallel(void (*fn)(void *), void *arg) {
  if (worker == nullptr || xTaskGetCurrentTaskHandle() != owner) {
    fn(arg);
    return;
  }
  job_fn = fn;
  job_arg = arg;
  xTaskNotifyGive(worker);  // the notification orders the writes above before the worker reads them
  fn(arg);
  xSemaphoreTake(done, portMAX_DELAY);  // the worker finishes its last part
}
#else
void parallel_start() {}
void parallel(void (*fn)(void *), void *arg) { fn(arg); }
#endif

}  // namespace esphome::ai_on_the_edge
