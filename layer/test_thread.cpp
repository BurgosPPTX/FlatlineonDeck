// Prueba del hilo de presentacion (FLATLINE_THREAD=1) en tiempo real, con hilos de verdad.
//
// Driver y compositor simulados como gamescope: MAILBOX (el juego nunca espera; si dos frames
// caen en el mismo refresco, el nuevo sustituye al anterior), VK_GOOGLE_display_timing, una
// GPU que trabaja en serie y la linea App medida como gamescope: cuando cada frame queda
// LISTO (llega y su GPU termino, commit_t::Signal). Comprueba:
//   - que nunca hay dos hilos a la vez en la cola (submit/present/waitidle) ni en la swapchain
//     (acquire/present/timing), como exige Vulkan;
//   - que tras vkQueueWaitIdle ya se entrego todo lo que el juego presento;
//   - que la linea App nunca baja de la meta y que en pantalla ningun frame dura menos;
//   - un juego que va justo de GPU (como Spider-Man en la Deck), comparado con el modo normal
//     y con el hilo sin la regla de la linea App (v1.6.0);
//   - el caso de RE4 (CPU 20 ms + GPU 25 ms, meta 33,33 ms).
//
//   zig c++ -std=c++17 -O1 -I <Vulkan-Headers>/include test_thread.cpp -o test_thread.exe -lwinmm

#include "flatline_layer.cpp"

#include <algorithm>
#include <atomic>
#include <random>
#include <string>
#include <thread>
#include <unordered_map>

#ifdef _WIN32
extern "C" __declspec(dllimport) unsigned __stdcall timeBeginPeriod(unsigned);
#endif

#define CHECK(cond)                                                     \
  do {                                                                  \
    if (!(cond)) {                                                      \
      fprintf(stderr, "FALLO %s:%d: %s\n", __FILE__, __LINE__, #cond); \
      exit(1);                                                          \
    }                                                                   \
  } while (0)

struct Obj { void* dispatch; };
static Obj g_inst{(void*)0x1111}, g_phys{(void*)0x1111}, g_dev{(void*)0x2222}, g_queue{(void*)0x2222};

static int64_t kP = 11'111'111;
static int64_t kPhase = 0;
static const int64_t kLatency = 1'000'000;

struct Mock {
  std::mutex m;
  std::atomic<int> q_busy{0}, sc_busy{0};
  std::atomic<int> races{0};
  int64_t gpu_free = 0;                    // la GPU hace un trabajo detras de otro
  std::unordered_map<uint64_t, int64_t> sem_time, fence_time;  // hora de senal (INT64_MAX = no)
  uint64_t next_handle = 0x5000;
  std::vector<int64_t> commits, app, shown;  // llegada, frame listo (linea App), refresco
  int64_t last_shown = 0;
  int dropped = 0;
  std::atomic<int> presented{0};           // presents que llegaron al driver
  std::atomic<int> bridges{0};             // puentes de GPU que envio la capa
  std::atomic<int> live{0};                // semaforos y fences de la capa sin destruir
  std::vector<std::pair<int64_t, VkPastPresentationTimingGOOGLE>> inflight;
  uint32_t next_image = 0;
} *M = nullptr;

// Espera activa exacta: en Windows sleep_for(30 us) dura 1-2 ms y falsearia la prueba.
static void busy_us(int us) { int64_t e = real_now_ns() + us * 1000; while (real_now_ns() < e) {} }

static int64_t next_vblank(int64_t t) { return kPhase + ((t - kPhase + kP - 1) / kP) * kP; }

struct Busy {
  std::atomic<int>& c;
  explicit Busy(std::atomic<int>& c) : c(c) {
    if (c.fetch_add(1) != 0) M->races++;
  }
  ~Busy() { c.fetch_sub(1); }
};

static VKAPI_ATTR VkResult VKAPI_CALL m_CreateInstance(const VkInstanceCreateInfo*, const VkAllocationCallbacks*, VkInstance* i) { *i = (VkInstance)&g_inst; return VK_SUCCESS; }
static VKAPI_ATTR void VKAPI_CALL m_DestroyInstance(VkInstance, const VkAllocationCallbacks*) {}
static VKAPI_ATTR VkResult VKAPI_CALL m_EnumDevExt(VkPhysicalDevice, const char*, uint32_t* n, VkExtensionProperties* p) {
  if (!p) { *n = 2; return VK_SUCCESS; }
  strcpy(p[0].extensionName, VK_KHR_SWAPCHAIN_EXTENSION_NAME);
  strcpy(p[1].extensionName, VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME);
  *n = 2; return VK_SUCCESS; }
static VKAPI_ATTR VkResult VKAPI_CALL m_CreateDevice(VkPhysicalDevice, const VkDeviceCreateInfo*, const VkAllocationCallbacks*, VkDevice* d) { *d = (VkDevice)&g_dev; return VK_SUCCESS; }
static VKAPI_ATTR void VKAPI_CALL m_DestroyDevice(VkDevice, const VkAllocationCallbacks*) {}
static VKAPI_ATTR VkResult VKAPI_CALL m_CreateSwapchain(VkDevice, const VkSwapchainCreateInfoKHR*, const VkAllocationCallbacks*, VkSwapchainKHR* s) { *s = (VkSwapchainKHR)(uintptr_t)0xABC0; return VK_SUCCESS; }
static VKAPI_ATTR void VKAPI_CALL m_DestroySwapchain(VkDevice, VkSwapchainKHR, const VkAllocationCallbacks*) {}
static VKAPI_ATTR VkResult VKAPI_CALL m_RefreshCycle(VkDevice, VkSwapchainKHR, VkRefreshCycleDurationGOOGLE* r) { r->refreshDuration = kP; return VK_SUCCESS; }

static VKAPI_ATTR VkResult VKAPI_CALL m_PastTiming(VkDevice, VkSwapchainKHR, uint32_t* n, VkPastPresentationTimingGOOGLE* p) {
  Busy b(M->sc_busy);
  std::lock_guard<std::mutex> l(M->m);
  int64_t now = real_now_ns();
  uint32_t avail = 0;
  while (avail < M->inflight.size() && M->inflight[avail].first <= now) avail++;
  if (!p) { *n = avail; return VK_SUCCESS; }
  uint32_t c = std::min(*n, avail);
  for (uint32_t i = 0; i < c; i++) p[i] = M->inflight[i].second;
  M->inflight.erase(M->inflight.begin(), M->inflight.begin() + c);
  *n = c; return VK_SUCCESS; }

// --- semaforos y fences simulados (hora a la que se senalan)
static uint64_t new_handle(std::unordered_map<uint64_t, int64_t>& map, int64_t t) {
  std::lock_guard<std::mutex> l(M->m);
  uint64_t h = ++M->next_handle;
  map[h] = t;
  return h;
}
static VKAPI_ATTR VkResult VKAPI_CALL m_CreateSemaphore(VkDevice, const VkSemaphoreCreateInfo*, const VkAllocationCallbacks*, VkSemaphore* s) {
  uint64_t h = new_handle(M->sem_time, INT64_MAX); memcpy(s, &h, 8); M->live++; return VK_SUCCESS; }
static VKAPI_ATTR void VKAPI_CALL m_DestroySemaphore(VkDevice, VkSemaphore s, const VkAllocationCallbacks*) {
  std::lock_guard<std::mutex> l(M->m); CHECK(M->sem_time.erase(h64(s)) == 1); M->live--; }
static VKAPI_ATTR VkResult VKAPI_CALL m_CreateFence(VkDevice, const VkFenceCreateInfo*, const VkAllocationCallbacks*, VkFence* f) {
  uint64_t h = new_handle(M->fence_time, INT64_MAX); memcpy(f, &h, 8); M->live++; return VK_SUCCESS; }
static VKAPI_ATTR void VKAPI_CALL m_DestroyFence(VkDevice, VkFence f, const VkAllocationCallbacks*) {
  std::lock_guard<std::mutex> l(M->m); CHECK(M->fence_time.erase(h64(f)) == 1); M->live--; }
static VKAPI_ATTR VkResult VKAPI_CALL m_ResetFences(VkDevice, uint32_t n, const VkFence* f) {
  std::lock_guard<std::mutex> l(M->m);
  for (uint32_t i = 0; i < n; i++) M->fence_time.at(h64(f[i])) = INT64_MAX;
  return VK_SUCCESS; }
static int64_t fence_t(VkFence f) { std::lock_guard<std::mutex> l(M->m); return M->fence_time.at(h64(f)); }
static VKAPI_ATTR VkResult VKAPI_CALL m_GetFenceStatus(VkDevice, VkFence f) {
  return real_now_ns() >= fence_t(f) ? VK_SUCCESS : VK_NOT_READY; }
static VKAPI_ATTR VkResult VKAPI_CALL m_WaitForFences(VkDevice, uint32_t n, const VkFence* f, VkBool32, uint64_t) {
  int64_t t = 0;
  for (uint32_t i = 0; i < n; i++) t = std::max(t, fence_t(f[i]));
  if (t == INT64_MAX) return VK_TIMEOUT;
  real_sleep_until(t);
  return VK_SUCCESS; }

// vkQueueSubmit: el juego envia su trabajo (con command buffers) o la capa su puente (vacio:
// termina cuando la GPU acaba todo lo anterior y senala su semaforo y su fence).
static VKAPI_ATTR VkResult VKAPI_CALL m_Submit(VkQueue, uint32_t n, const VkSubmitInfo* si, VkFence f) {
  Busy b(M->q_busy);
  busy_us(30);  // lo que tarda un envio; agranda la ventana de carrera
  std::lock_guard<std::mutex> l(M->m);
  int64_t done = std::max(real_now_ns(), M->gpu_free);
  for (uint32_t i = 0; i < n; i++) {
    for (uint32_t j = 0; j < si[i].waitSemaphoreCount; j++) {
      int64_t w = M->sem_time.at(h64(si[i].pWaitSemaphores[j]));
      CHECK(w != INT64_MAX);  // nadie espera a un semaforo sin senal pendiente
      done = std::max(done, w);
    }
    for (uint32_t j = 0; j < si[i].signalSemaphoreCount; j++) {
      CHECK(M->sem_time.at(h64(si[i].pSignalSemaphores[j])) == INT64_MAX);  // binario: no se senala dos veces
      M->sem_time[h64(si[i].pSignalSemaphores[j])] = done;
    }
  }
  if (n && si[0].signalSemaphoreCount) M->bridges++;
  if (f) { CHECK(M->fence_time.at(h64(f)) == INT64_MAX); M->fence_time[h64(f)] = done; }
  return VK_SUCCESS; }
static VKAPI_ATTR VkResult VKAPI_CALL m_WaitIdle(VkQueue) {
  Busy b(M->q_busy);
  return VK_SUCCESS; }
static VKAPI_ATTR VkResult VKAPI_CALL m_DeviceWaitIdle(VkDevice) {
  Busy b(M->q_busy);
  return VK_SUCCESS; }
static VKAPI_ATTR VkResult VKAPI_CALL m_Acquire(VkDevice, VkSwapchainKHR, uint64_t timeout, VkSemaphore, VkFence, uint32_t* idx) {
  Busy b(M->sc_busy);
  if (g_thread && timeout != 0) M->races++;  // con el hilo, la capa pide la imagen sin esperar
  std::lock_guard<std::mutex> l(M->m);
  *idx = M->next_image++ % 3;
  return VK_SUCCESS; }

static VKAPI_ATTR VkResult VKAPI_CALL m_Present(VkQueue, const VkPresentInfoKHR* p) {
  Busy bq(M->q_busy);
  Busy bs(M->sc_busy);
  int64_t desired = 0;
  uint32_t id = 0;
  for (auto* s = (const VkBaseInStructure*)p->pNext; s; s = s->pNext)
    if (s->sType == VK_STRUCTURE_TYPE_PRESENT_TIMES_INFO_GOOGLE) {
      auto* t = (const VkPresentTimesInfoGOOGLE*)s;
      desired = int64_t(t->pTimes[0].desiredPresentTime);
      id = t->pTimes[0].presentID;
    }
  std::lock_guard<std::mutex> l(M->m);
  int64_t now = real_now_ns();
  int64_t ready = 0;  // cuando terminan los semaforos que espera el present (la GPU del frame)
  for (uint32_t i = 0; i < p->waitSemaphoreCount; i++) {
    int64_t& w = M->sem_time.at(h64(p->pWaitSemaphores[i]));
    CHECK(w != INT64_MAX);
    ready = std::max(ready, w);
    w = INT64_MAX;  // el present consume el semaforo binario
  }
  const int64_t listo = std::max(now, ready);  // gamescope: commit_t::Signal -> linea App
  M->commits.push_back(now);
  M->app.push_back(listo);
  int64_t shown = next_vblank(std::max(listo + kLatency, desired));
  if (M->last_shown && shown <= M->last_shown && !M->shown.empty()) {
    M->dropped++;  // MAILBOX: sustituye al que aun no habia salido
    M->shown.pop_back();
    if (!M->inflight.empty()) M->inflight.pop_back();
    shown = M->last_shown;
  }
  M->last_shown = shown;
  M->shown.push_back(shown);
  M->inflight.push_back({shown, {id, uint64_t(desired), uint64_t(shown), uint64_t(shown), 0}});
  M->presented++;
  busy_us(50);
  return VK_SUCCESS; }

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL m_gipa(VkInstance, const char* n) {
  std::string s(n);
#define R(name, fn) if (s == name) return (PFN_vkVoidFunction)&fn
  R("vkCreateInstance", m_CreateInstance); R("vkDestroyInstance", m_DestroyInstance);
  R("vkEnumerateDeviceExtensionProperties", m_EnumDevExt); R("vkCreateDevice", m_CreateDevice);
  return nullptr; }
static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL m_gdpa(VkDevice, const char* n) {
  std::string s(n);
  R("vkDestroyDevice", m_DestroyDevice); R("vkCreateSwapchainKHR", m_CreateSwapchain);
  R("vkDestroySwapchainKHR", m_DestroySwapchain); R("vkQueuePresentKHR", m_Present);
  R("vkGetRefreshCycleDurationGOOGLE", m_RefreshCycle); R("vkGetPastPresentationTimingGOOGLE", m_PastTiming);
  R("vkQueueSubmit", m_Submit); R("vkQueueWaitIdle", m_WaitIdle); R("vkDeviceWaitIdle", m_DeviceWaitIdle);
  R("vkAcquireNextImageKHR", m_Acquire);
  R("vkCreateSemaphore", m_CreateSemaphore); R("vkDestroySemaphore", m_DestroySemaphore);
  R("vkCreateFence", m_CreateFence); R("vkDestroyFence", m_DestroyFence); R("vkResetFences", m_ResetFences);
  R("vkGetFenceStatus", m_GetFenceStatus); R("vkWaitForFences", m_WaitForFences);
#undef R
  return nullptr; }

struct Game {
  int64_t cpu, cpu_jitter;   // CPU por frame (+- aleatorio)
  int64_t gpu, gpu_jitter;   // GPU por frame (+- aleatorio)
  int spike_every = 0;       // cada cuantos frames un pico de GPU (0 = ninguno)
  int64_t spike_gpu = 0;
  bool latency1 = false;     // dxgi.maxFrameLatency=1: antes de presentar, espera a la GPU del anterior
};

struct Result {
  int64_t app_min = INT64_MAX;  // linea App: minimo
  double app_below = 0;         // % bajo la meta por mas de 0,05 ms (lo que se ve)
  double app_at_goal = 0;       // % en la meta (+0,05 ms)
  int64_t shown_min = INT64_MAX;
  double shown_exact = 0;
  int dropped = 0;
  double fps = 0;
};

static Result run(bool thread, bool app_rule, uint32_t interval, double hz, int frames, const Game& g, bool stress) {
  M = new Mock();
  kP = int64_t(1e9 / hz + 0.5);
  kPhase = real_now_ns() % kP + 1'234'567;
  g_interval = interval;
  g_thread = thread;
  g_app_rule = app_rule;
  g_period_env = 0;
  g_now = real_now_ns;
  g_sleep_until = real_sleep_until;

  VkNegotiateLayerInterface neg{LAYER_NEGOTIATE_INTERFACE_STRUCT, nullptr, 2};
  vkNegotiateLoaderLayerInterfaceVersion(&neg);
  auto gipa = neg.pfnGetInstanceProcAddr;
  VkLayerInstanceLink ilink{nullptr, m_gipa, nullptr};
  VkLayerInstanceCreateInfo ilci{VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO, nullptr, VK_LAYER_LINK_INFO};
  ilci.u.pLayerInfo = &ilink;
  VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, &ilci};
  VkInstance inst;
  CHECK(((PFN_vkCreateInstance)gipa(nullptr, "vkCreateInstance"))(&ici, nullptr, &inst) == VK_SUCCESS);
  VkLayerDeviceLink dlink{nullptr, m_gipa, m_gdpa};
  VkLayerDeviceCreateInfo dlci{VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO, nullptr, VK_LAYER_LINK_INFO};
  dlci.u.pLayerInfo = &dlink;
  VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &dlci};
  VkDevice dev;
  CHECK(((PFN_vkCreateDevice)gipa(inst, "vkCreateDevice"))((VkPhysicalDevice)&g_phys, &dci, nullptr, &dev) == VK_SUCCESS);
  auto gdpa = (PFN_vkGetDeviceProcAddr)gipa(inst, "vkGetDeviceProcAddr");
  VkSwapchainCreateInfoKHR sci{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
  sci.minImageCount = 3; sci.imageExtent = {1280, 800}; sci.imageArrayLayers = 1;
  VkSwapchainKHR sc;
  CHECK(((PFN_vkCreateSwapchainKHR)gdpa(dev, "vkCreateSwapchainKHR"))(dev, &sci, nullptr, &sc) == VK_SUCCESS);

  auto present = (PFN_vkQueuePresentKHR)gdpa(dev, "vkQueuePresentKHR");
  auto submit = (PFN_vkQueueSubmit)gdpa(dev, "vkQueueSubmit");
  auto waitidle = (PFN_vkQueueWaitIdle)gdpa(dev, "vkQueueWaitIdle");
  auto acquire = (PFN_vkAcquireNextImageKHR)gdpa(dev, "vkAcquireNextImageKHR");
  if (thread) CHECK(submit != (PFN_vkQueueSubmit)&m_Submit);  // la capa engancha las colas

  // Otro hilo del juego (como el de envios de DXVK) usando la misma cola sin parar.
  std::atomic<bool> done{false};
  std::thread side;
  if (stress)
    side = std::thread([&] {
      while (!done) {
        submit((VkQueue)&g_queue, 0, nullptr, VK_NULL_HANDLE);
        std::this_thread::sleep_for(std::chrono::microseconds(300));
      }
    });

  std::mt19937 rng(42 + interval);
  std::uniform_int_distribution<int64_t> cjit(-g.cpu_jitter, g.cpu_jitter), gjit(-g.gpu_jitter, g.gpu_jitter);
  int64_t prev_ready = 0;
  for (int f = 0; f < frames; f++) {
    uint32_t idx = 0;
    CHECK(acquire(dev, sc, UINT64_MAX, VK_NULL_HANDLE, VK_NULL_HANDLE, &idx) == VK_SUCCESS);
    real_sleep_until(real_now_ns() + g.cpu + (g.cpu_jitter ? cjit(rng) : 0));  // CPU del juego
    int64_t gpu = g.gpu + (g.gpu_jitter ? gjit(rng) : 0);
    if (g.spike_every && f % g.spike_every == g.spike_every - 1) gpu = g.spike_gpu;
    // El juego envia el trabajo de GPU del frame y su semaforo de "render terminado".
    VkSemaphore rendered;
    int64_t ready;
    {
      std::lock_guard<std::mutex> l(M->m);
      int64_t now = real_now_ns();
      ready = std::max(now, M->gpu_free) + gpu;  // GPU en serie
      M->gpu_free = ready;
      uint64_t h = ++M->next_handle;
      M->sem_time[h] = ready;
      memcpy(&rendered, &h, 8);
    }
    submit((VkQueue)&g_queue, 0, nullptr, VK_NULL_HANDLE);
    if (g.latency1 && prev_ready) real_sleep_until(prev_ready);  // maxFrameLatency=1
    prev_ready = ready;
    VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, nullptr, 1, &rendered, 1, &sc, &idx, nullptr};
    VkResult r = present((VkQueue)&g_queue, &pi);
    CHECK(r == VK_SUCCESS);
    if (f % 97 == 96) {
      CHECK(waitidle((VkQueue)&g_queue) == VK_SUCCESS);
      CHECK(M->presented.load() == f + 1);  // tras WaitIdle ya se entrego todo
    }
  }
  done = true;
  if (side.joinable()) side.join();
  ((PFN_vkDestroySwapchainKHR)gdpa(dev, "vkDestroySwapchainKHR"))(dev, sc, nullptr);
  CHECK(M->presented.load() == frames);  // al destruir la swapchain no se pierde ningun frame
  ((PFN_vkDestroyDevice)gdpa(dev, "vkDestroyDevice"))(dev, nullptr);
  ((PFN_vkDestroyInstance)gipa(inst, "vkDestroyInstance"))(inst, nullptr);

  CHECK(M->races.load() == 0);
  if (thread && app_rule) CHECK(M->bridges.load() == frames);  // un puente de GPU por frame
  if (!thread || !app_rule) CHECK(M->bridges.load() == 0);     // sin el hilo, nada cambia
  CHECK(M->live.load() == 0);  // al destruir el dispositivo se borran sus semaforos y fences

  const int64_t goal = kP * interval;
  Result res;
  res.dropped = M->dropped;
  int below = 0, at = 0, n = 0;
  for (size_t i = 20; i < M->app.size(); i++) {
    int64_t iv = M->app[i] - M->app[i - 1];
    res.app_min = std::min(res.app_min, iv);
    if (iv < goal - 50'000) below++;
    if (iv >= goal - 50'000 && iv <= goal + 50'000) at++;
    n++;
  }
  int shown_ok = 0;
  for (size_t i = 20; i < M->shown.size(); i++) {
    int64_t iv = M->shown[i] - M->shown[i - 1];
    res.shown_min = std::min(res.shown_min, iv);
    if (iv == goal) shown_ok++;
  }
  res.app_below = 100.0 * below / n;
  res.app_at_goal = 100.0 * at / n;
  res.shown_exact = 100.0 * shown_ok / std::max<size_t>(1, M->shown.size() - 20);
  res.fps = 1e9 * double(M->app.size() - 21) / double(M->app.back() - M->app[20]);
  delete M;
  g_app_rule = true;
  return res;
}

static void show(const char* name, const Result& r) {
  printf("    %-24s App minimo %6.2f ms, bajo la meta (>0,05 ms) %5.1f%%, en la meta %5.1f%% | pantalla minimo %6.2f ms, exacta %5.1f%% | descartados %d | %5.1f FPS\n",
         name, r.app_min / 1e6, r.app_below, r.app_at_goal, r.shown_min / 1e6, r.shown_exact, r.dropped, r.fps);
}

// Con el hilo y la regla, la linea App nunca baja de la meta. En Windows el reloj despierta
// con unos microsegundos de error: se admiten 0,05 ms.
static void check_rule(const Result& r, int64_t goal) {
  CHECK(r.app_min >= goal - 50'000);
  CHECK(r.shown_min >= goal);
  CHECK(r.dropped == 0);
}

int main() {
#ifdef _WIN32
  timeBeginPeriod(1);
#endif
  g_spin_ns = 4'000'000;  // Windows despierta con 1-3 ms de error: espera activa los ultimos 4 ms

  // Juego que va justo de GPU, como Spider-Man en la Deck (proporcional a la meta):
  // CPU 30-60 %, GPU 60-93 %, dxgi.maxFrameLatency=1.
  struct Case { const char* name; uint32_t n; double hz; int frames; };
  const Case cases[] = {{"30 FPS a 90 Hz (33,33 ms)", 3, 90, 240}, {"40 FPS a 80 Hz (25 ms)", 2, 80, 300},
                        {"60 FPS a 60 Hz (16,67 ms)", 1, 60, 420}, {"90 FPS a 90 Hz (11,11 ms)", 1, 90, 540}};
  printf("Juego justo de GPU (como Spider-Man), linea App medida como gamescope:\n");
  for (const Case& c : cases) {
    const int64_t goal = int64_t(1e9 / c.hz + 0.5) * c.n;
    Game g{goal * 45 / 100, goal * 15 / 100, goal * 765 / 1000, goal * 165 / 1000, 0, 0, true};
    printf("  %s\n", c.name);
    Result normal = run(false, true, c.n, c.hz, c.frames, g, false);
    show("modo normal (v1.6.0)", normal);
    Result old_thread = run(true, false, c.n, c.hz, c.frames, g, true);
    show("hilo sin regla (v1.6.0)", old_thread);
    Result now = run(true, true, c.n, c.hz, c.frames, g, true);
    show("hilo con regla App", now);
    check_rule(now, goal);
    CHECK(now.fps >= normal.fps - 1.0);  // sin perder FPS frente al modo normal
  }

  printf("  30 FPS a 90 Hz con picos de GPU (40 ms cada 41 frames)\n");
  {
    const int64_t goal = 3 * 11'111'111;
    Game g{goal * 45 / 100, goal * 15 / 100, goal * 765 / 1000, goal * 165 / 1000, 41, 40'000'000, true};
    Result old_thread = run(true, false, 3, 90, 240, g, true);
    show("hilo sin regla (v1.6.0)", old_thread);
    Result now = run(true, true, 3, 90, 240, g, true);
    show("hilo con regla App", now);
    CHECK(now.app_min >= goal - 50'000 && now.dropped == 0);
  }

  printf("Hilo de presentacion, otros casos:\n");
  {
    Game g{20'000'000, 8'000'000, 2'000'000, 0};
    Result a = run(true, true, 3, 90, 240, g, true);
    show("30 @90, CPU 12-28 ms", a);
    check_rule(a, 3 * 11'111'111);
    CHECK(a.shown_exact >= 95);
  }
  {
    Game g{4'000'000, 2'000'000, 2'000'000, 0};
    Result c = run(true, true, 1, 90, 360, g, true);
    show("90 @90, CPU 2-6 ms", c);
    check_rule(c, 11'111'111);
    CHECK(c.fps < 90.5 && c.fps > 88.5);
  }
  printf("  RE4 (CPU 20 ms + GPU 25 ms, latencia 1, meta 33,33 ms)\n");
  {
    Game g{20'000'000, 0, 25'000'000, 0, 0, 0, true};
    Result n = run(false, true, 3, 90, 150, g, false);
    show("modo normal", n);
    Result t = run(true, true, 3, 90, 150, g, true);
    show("hilo con regla App", t);
    check_rule(t, 3 * 11'111'111);
    CHECK(t.shown_exact >= 95 && t.fps > 29.5);
  }
  printf("OK todo\n");
  return 0;
}
