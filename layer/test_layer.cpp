// Prueba de la capa v2 contra un driver y un compositor simulados.
//
// El compositor muestra cada frame en el primer refresco (rejilla de 90 Hz con
// un desfase cualquiera) que sea >= max(llegada, desiredPresentTime), como hace
// gamescope con VK_GOOGLE_display_timing. El juego tarda entre 10 y 70 ms por
// frame. Se comprueba que ningun frame mostrado dure menos de N refrescos.
//
//   zig c++ -std=c++17 -I <Vulkan-Headers>/include test_layer.cpp -o test_layer.exe

#include "flatline_layer.cpp"

#include <algorithm>
#include <random>
#include <string>
#include <unordered_map>

#define CHECK(cond)                                                     \
  do {                                                                  \
    if (!(cond)) {                                                      \
      fprintf(stderr, "FALLO %s:%d: %s\n", __FILE__, __LINE__, #cond); \
      exit(1);                                                          \
    }                                                                   \
  } while (0)

// ------------------------------------------------------------ reloj falso

static int64_t g_sim = 1'000'000'000;
static int64_t sim_now() { return g_sim; }
static void sim_sleep_until(int64_t t) { if (t > g_sim) g_sim = t; }

// ---------------------------------------------------------------- mocks

struct Obj { void* dispatch; };
static Obj g_inst{(void*)0x1111}, g_phys{(void*)0x1111}, g_dev{(void*)0x2222}, g_queue{(void*)0x2222};

static int64_t kP = 11'111'111;            // 90 Hz (las pruebas de 60 Hz lo cambian)
static const int64_t kPhase = 3'300'000;   // desfase de la rejilla del compositor
static const int64_t kLatency = 1'000'000; // del present al compositor

struct Mock {
  bool offer_timing = true;
  bool device_got_timing = false;
  VkPresentModeKHR sc_mode = VK_PRESENT_MODE_MAX_ENUM_KHR;
  std::vector<VkPastPresentationTimingGOOGLE> pending;  // aun no leidos por la capa
  std::vector<int64_t> shown;                            // instantes en que se mostro cada frame
  std::vector<int64_t> released;                         // instantes en que la capa solto cada frame
  int64_t last_shown = 0;
  bool saw_times = false;
  int64_t gpu_time = 0;                                  // lo que tarda la GPU tras el present
  int64_t gpu_free = 0;                                  // la GPU hace un frame detras de otro
  std::vector<std::pair<int64_t, VkPastPresentationTimingGOOGLE>> inflight;  // aun no mostrados
  // MAILBOX, como gamescope de verdad: el juego nunca espera y, si dos frames caen en el
  // mismo refresco, el nuevo sustituye al que aun no se habia mostrado (descartado).
  bool mailbox = false;
  int dropped = 0;
  bool gpu_pending = false;                              // el trabajo de GPU del frame aun no empezo
  std::vector<int64_t> app;                              // linea App de gamescope: frame LISTO
} M;
static bool g_mailbox = false;
static int64_t g_last_period = 0;  // periodo de pantalla que midio la capa (calibrado)
static std::string g_live_json, g_live_line;  // lo ultimo que escribio la lectura en vivo

static int64_t next_vblank(int64_t t) {
  int64_t k = (t - kPhase + kP - 1) / kP;
  return kPhase + k * kP;
}

static VKAPI_ATTR VkResult VKAPI_CALL m_CreateInstance(const VkInstanceCreateInfo*, const VkAllocationCallbacks*, VkInstance* i) { *i = (VkInstance)&g_inst; return VK_SUCCESS; }
static VKAPI_ATTR void VKAPI_CALL m_DestroyInstance(VkInstance, const VkAllocationCallbacks*) {}
static VKAPI_ATTR VkResult VKAPI_CALL m_EnumDevExt(VkPhysicalDevice, const char*, uint32_t* n, VkExtensionProperties* p) {
  uint32_t count = M.offer_timing ? 2 : 1;
  if (!p) { *n = count; return VK_SUCCESS; }
  strcpy(p[0].extensionName, VK_KHR_SWAPCHAIN_EXTENSION_NAME);
  if (M.offer_timing) strcpy(p[1].extensionName, VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME);
  *n = count; return VK_SUCCESS; }
static VKAPI_ATTR VkResult VKAPI_CALL m_CreateDevice(VkPhysicalDevice, const VkDeviceCreateInfo* ci, const VkAllocationCallbacks*, VkDevice* d) {
  for (uint32_t i = 0; i < ci->enabledExtensionCount; i++)
    if (!strcmp(ci->ppEnabledExtensionNames[i], VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME)) M.device_got_timing = true;
  *d = (VkDevice)&g_dev; return VK_SUCCESS; }
static VKAPI_ATTR void VKAPI_CALL m_DestroyDevice(VkDevice, const VkAllocationCallbacks*) {}
static VKAPI_ATTR VkResult VKAPI_CALL m_CreateSwapchain(VkDevice, const VkSwapchainCreateInfoKHR* ci, const VkAllocationCallbacks*, VkSwapchainKHR* s) {
  M.sc_mode = ci->presentMode; *s = (VkSwapchainKHR)(uintptr_t)0xABC0; return VK_SUCCESS; }
static VKAPI_ATTR void VKAPI_CALL m_DestroySwapchain(VkDevice, VkSwapchainKHR, const VkAllocationCallbacks*) {}
static VKAPI_ATTR VkResult VKAPI_CALL m_RefreshCycle(VkDevice, VkSwapchainKHR, VkRefreshCycleDurationGOOGLE* r) { r->refreshDuration = kP; return VK_SUCCESS; }
static void release_feedback() {
  // gamescope solo informa de un frame cuando ya se mostro
  while (!M.inflight.empty() && M.inflight.front().first <= g_sim) {
    M.pending.push_back(M.inflight.front().second);
    M.inflight.erase(M.inflight.begin());
  }
}
static VKAPI_ATTR VkResult VKAPI_CALL m_PastTiming(VkDevice, VkSwapchainKHR, uint32_t* n, VkPastPresentationTimingGOOGLE* p) {
  release_feedback();
  if (!p) { *n = uint32_t(M.pending.size()); return VK_SUCCESS; }
  uint32_t c = std::min<uint32_t>(*n, uint32_t(M.pending.size()));
  for (uint32_t i = 0; i < c; i++) p[i] = M.pending[i];
  M.pending.erase(M.pending.begin(), M.pending.begin() + c);
  *n = c; return VK_SUCCESS; }
// Semaforos y fences simulados: hora en que se senalan (INT64_MAX = sin senalar).
static std::unordered_map<uint64_t, int64_t> g_sem_time, g_fence_time;
static uint64_t g_next_handle = 0x5000;
static VKAPI_ATTR VkResult VKAPI_CALL m_CreateSemaphore(VkDevice, const VkSemaphoreCreateInfo*, const VkAllocationCallbacks*, VkSemaphore* s) {
  uint64_t h = ++g_next_handle; g_sem_time[h] = INT64_MAX; memcpy(s, &h, 8); return VK_SUCCESS; }
static VKAPI_ATTR void VKAPI_CALL m_DestroySemaphore(VkDevice, VkSemaphore s, const VkAllocationCallbacks*) { g_sem_time.erase(h64(s)); }
static VKAPI_ATTR VkResult VKAPI_CALL m_CreateFence(VkDevice, const VkFenceCreateInfo*, const VkAllocationCallbacks*, VkFence* f) {
  uint64_t h = ++g_next_handle; g_fence_time[h] = INT64_MAX; memcpy(f, &h, 8); return VK_SUCCESS; }
static VKAPI_ATTR void VKAPI_CALL m_DestroyFence(VkDevice, VkFence f, const VkAllocationCallbacks*) { g_fence_time.erase(h64(f)); }
static VKAPI_ATTR VkResult VKAPI_CALL m_ResetFences(VkDevice, uint32_t n, const VkFence* f) {
  for (uint32_t i = 0; i < n; i++) { CHECK(g_fence_time.count(h64(f[i]))); g_fence_time[h64(f[i])] = INT64_MAX; } return VK_SUCCESS; }
static VKAPI_ATTR VkResult VKAPI_CALL m_GetFenceStatus(VkDevice, VkFence f) {
  return g_sim >= g_fence_time.at(h64(f)) ? VK_SUCCESS : VK_NOT_READY; }
static VKAPI_ATTR VkResult VKAPI_CALL m_WaitForFences(VkDevice, uint32_t n, const VkFence* f, VkBool32, uint64_t) {
  int64_t t = 0;
  for (uint32_t i = 0; i < n; i++) t = std::max(t, g_fence_time.at(h64(f[i])));
  if (t == INT64_MAX) return VK_TIMEOUT;
  sim_sleep_until(t); return VK_SUCCESS; }
// Envio vacio (el puente de la capa): termina cuando la GPU acaba todo lo anterior.
static VKAPI_ATTR VkResult VKAPI_CALL m_QueueSubmit(VkQueue, uint32_t n, const VkSubmitInfo* si, VkFence f) {
  int64_t done = std::max(g_sim, M.gpu_free) + (M.gpu_pending ? M.gpu_time : 0);
  M.gpu_pending = false;
  M.gpu_free = done;
  for (uint32_t i = 0; i < n; i++) {
    CHECK(si[i].commandBufferCount == 0);
    for (uint32_t j = 0; j < si[i].signalSemaphoreCount; j++) {
      CHECK(g_sem_time.count(h64(si[i].pSignalSemaphores[j])));
      g_sem_time[h64(si[i].pSignalSemaphores[j])] = done;
    }
  }
  if (f) { CHECK(g_fence_time.at(h64(f)) == INT64_MAX); g_fence_time[h64(f)] = done; }
  return VK_SUCCESS; }

static VKAPI_ATTR VkResult VKAPI_CALL m_Present(VkQueue, const VkPresentInfoKHR* p) {
  int64_t desired = 0;
  uint32_t id = 0;
  for (auto* s = (const VkBaseInStructure*)p->pNext; s; s = s->pNext)
    if (s->sType == VK_STRUCTURE_TYPE_PRESENT_TIMES_INFO_GOOGLE) {
      auto* t = (const VkPresentTimesInfoGOOGLE*)s;
      CHECK(t->swapchainCount == 1);
      desired = int64_t(t->pTimes[0].desiredPresentTime);
      id = t->pTimes[0].presentID;
      M.saw_times = true;
    }
  M.released.push_back(g_sim);
  // Cuando queda LISTO el frame: el semaforo del puente de la capa o, sin puente, cuando la
  // GPU acaba (en serie, en paralelo a la CPU).
  int64_t ready = -1;
  for (uint32_t i = 0; i < p->waitSemaphoreCount; i++) {
    auto it = g_sem_time.find(h64(p->pWaitSemaphores[i]));
    if (it != g_sem_time.end()) { CHECK(it->second != INT64_MAX); ready = std::max(ready, it->second); it->second = INT64_MAX; }
  }
  if (ready < 0) {
    ready = std::max(g_sim, M.gpu_free) + (M.gpu_pending ? M.gpu_time : 0);
    M.gpu_pending = false;
    M.gpu_free = std::max(M.gpu_free, ready);
  }
  // Linea App de gamescope (commit_t::Signal): cuando el frame llega y esta listo.
  const int64_t listo = std::max(g_sim, ready);  // llega al compositor y esta terminado
  M.app.push_back(listo);
  // Compositor: primer refresco >= llegada y >= deseado, y nunca dos frames en el mismo refresco (FIFO).
  int64_t t = std::max(listo + kLatency, desired);
  if (M.last_shown && !M.mailbox) t = std::max(t, M.last_shown + 1);
  int64_t shown = next_vblank(t);
  if (M.mailbox && M.last_shown && shown <= M.last_shown && !M.shown.empty()) {
    // el anterior aun no habia salido: se descarta y su refresco es para este
    M.dropped++;
    M.shown.pop_back();
    if (!M.inflight.empty()) M.inflight.pop_back();
    shown = M.last_shown;
  }
  M.last_shown = shown;
  M.shown.push_back(shown);
  M.inflight.push_back({shown, {id, uint64_t(desired), uint64_t(shown), uint64_t(shown), 0}});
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
  if (M.device_got_timing) { R("vkGetRefreshCycleDurationGOOGLE", m_RefreshCycle); R("vkGetPastPresentationTimingGOOGLE", m_PastTiming); }
  R("vkQueueSubmit", m_QueueSubmit); R("vkCreateSemaphore", m_CreateSemaphore); R("vkDestroySemaphore", m_DestroySemaphore);
  R("vkCreateFence", m_CreateFence); R("vkDestroyFence", m_DestroyFence); R("vkResetFences", m_ResetFences);
  R("vkGetFenceStatus", m_GetFenceStatus); R("vkWaitForFences", m_WaitForFences);
#undef R
  return nullptr; }

// ------------------------------------------------------------------ test

// latency: cuantos frames puede llevar el juego por delante de la pantalla (0 = sin limite).
// Con dxgi.maxFrameLatency=1 el juego no empieza el frame k hasta que sale el k-1.
static int g_bad_last = 0;
static void run(uint32_t interval, bool timing, int64_t fixed_work = 0, int latency = 0, int64_t fixed_gpu = 0) {
  M = Mock();
  M.offer_timing = timing;
  M.mailbox = g_mailbox;
  g_interval = interval;
  g_now = sim_now;
  g_sleep_until = sim_sleep_until;
  g_sim = 1'000'000'000;

  VkNegotiateLayerInterface neg{LAYER_NEGOTIATE_INTERFACE_STRUCT, nullptr, 2};
  CHECK(vkNegotiateLoaderLayerInterfaceVersion(&neg) == VK_SUCCESS);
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
  const char* app_exts[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
  VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &dlci};
  dci.enabledExtensionCount = 1;
  dci.ppEnabledExtensionNames = app_exts;
  VkDevice dev;
  CHECK(((PFN_vkCreateDevice)gipa(inst, "vkCreateDevice"))((VkPhysicalDevice)&g_phys, &dci, nullptr, &dev) == VK_SUCCESS);
  CHECK(M.device_got_timing == timing);  // la capa activa display timing solo si existe
  CHECK(dci.ppEnabledExtensionNames == app_exts && dci.enabledExtensionCount == 1);  // sin tocar lo de la app

  auto gdpa = (PFN_vkGetDeviceProcAddr)gipa(inst, "vkGetDeviceProcAddr");
  VkSwapchainCreateInfoKHR sci{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
  sci.minImageCount = 3; sci.imageExtent = {1280, 800}; sci.imageArrayLayers = 1;
  sci.presentMode = VK_PRESENT_MODE_MAILBOX_KHR;
  VkSwapchainKHR sc;
  CHECK(((PFN_vkCreateSwapchainKHR)gdpa(dev, "vkCreateSwapchainKHR"))(dev, &sci, nullptr, &sc) == VK_SUCCESS);
  CHECK(M.sc_mode == VK_PRESENT_MODE_FIFO_KHR);

  auto present = (PFN_vkQueuePresentKHR)gdpa(dev, "vkQueuePresentKHR");
  std::mt19937 rng(1234 + interval);
  std::uniform_int_distribution<int> ms(10, 45);
  const int frames = 600;
  for (int f = 0; f < frames; f++) {
    if (latency && f >= latency && size_t(f - latency) < M.shown.size())
      g_sim = std::max(g_sim, M.shown[f - latency]);  // espera a que salga el frame k-latency
    int64_t work = int64_t(ms(rng)) * 1'000'000;
    if (f % 37 == 0) work = 70'000'000;          // pico: frame muy tardio
    if (fixed_work) work = fixed_work;             // juego que siempre llega a tiempo
    g_sim += work;                                 // el juego prepara el frame (CPU)
    // GPU: casi siempre rapida, a veces termina tarde (despues del refresco pedido)
    M.gpu_time = (f % 11 == 0) ? int64_t(ms(rng) / 2) * 1'000'000 : 2'000'000;
    if (fixed_work) M.gpu_time = fixed_gpu ? fixed_gpu : 1'000'000;
    M.gpu_pending = true;
    uint32_t idx = 0;
    VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, nullptr, 0, nullptr, 1, &sc, &idx, nullptr};
    CHECK(present((VkQueue)&g_queue, &pi) == VK_SUCCESS);
  }

  const int64_t goal = kP * interval;
  if (M.mailbox) {
    // Lo que ve el overlay en la linea App: cada cuanto suelta la capa un frame.
    int64_t min_rel = INT64_MAX; double sum = 0; int cnt = 0;
    for (size_t i = 11; i < M.released.size(); i++) {
      int64_t d = M.released[i] - M.released[i - 1];
      min_rel = std::min(min_rel, d); sum += d; cnt++;
    }
    printf("   MAILBOX %.0f Hz, N=%u, %s, %s: App minimo %.2f ms, medio %.2f ms; %zu mostrados, %d descartados\n",
           1e9 / kP, interval, timing ? "display timing" : "temporizador",
           fixed_work ? "juego rapido" : "juego irregular", min_rel / 1e6, sum / cnt / 1e6, M.shown.size(), M.dropped);
    // El juego queda frenado a la meta: nunca suelta frames mas rapido que la rejilla.
    CHECK(min_rel >= goal - kP / 4);
    if (fixed_work) CHECK(M.dropped == 0);
  }
  if (fixed_work) {
    // El juego llega siempre a tiempo: cada frame debe durar EXACTAMENTE la meta.
    int bad = 0;
    for (size_t i = 10; i < M.shown.size(); i++)
      if (M.shown[i] - M.shown[i - 1] != goal) bad++;
    g_bad_last = bad;
    if (latency) { printf("   latencia %d, cola=%d, %.0f ms/frame, N=%u: %d de %zu frames fuera de la meta\n",
                          latency, int(g_queue_mode), fixed_work / 1e6, interval, bad, M.shown.size() - 10); return; }
    printf("OK juego a tiempo (%.0f ms/frame), N=%u, %s: %d de %zu frames fuera de la meta\n",
           fixed_work / 1e6, interval, timing ? "display timing" : "temporizador", bad, M.shown.size() - 10);
    CHECK(bad == 0);
  } else if (timing) {
    CHECK(M.saw_times);
    // Lo que importa: lo que se ve en pantalla. Ningun frame dura menos de N refrescos.
    int64_t min_iv = INT64_MAX; int at_goal = 0;
    for (size_t i = 1; i < M.shown.size(); i++) {
      int64_t iv = M.shown[i] - M.shown[i - 1];
      min_iv = std::min(min_iv, iv);
      if (iv == goal) at_goal++;
      CHECK(iv >= goal);
    }
    printf("OK display timing, N=%u: %zu frames, minimo en pantalla %.2f ms, %d%% exactos en la meta\n",
           interval, M.shown.size(), min_iv / 1e6, int(100.0 * at_goal / (M.shown.size() - 1)));
  } else {
    CHECK(!M.saw_times);
    // Sin rejilla: la capa suelta los frames con al menos N refrescos de separacion.
    int64_t min_rel = INT64_MAX;
    for (size_t i = 1; i < M.released.size(); i++) {
      min_rel = std::min(min_rel, M.released[i] - M.released[i - 1]);
      // Con N=1 la capa no separa los frames: lo garantiza el FIFO del compositor (abajo).
      if (interval > 1) CHECK(M.released[i] - M.released[i - 1] >= goal);
      if (interval == 1) CHECK(M.shown[i] - M.shown[i - 1] >= goal);
    }
    printf("OK temporizador,    N=%u: %zu frames, separacion minima al soltar %.2f ms\n",
           interval, M.released.size(), min_rel / 1e6);
  }
  if (Swapchain* s = swapchain_of(sc)) g_last_period = s->period;
  std::string live_json, live_line;
  if (g_live) {
    auto read_all = [](const std::string& p) {
      std::string out;
      if (FILE* f = fopen(p.c_str(), "rb")) {
        char buf[2048];
        size_t n;
        while ((n = fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, n);
        fclose(f);
      }
      return out;
    };
    live_json = read_all(live_json_path());
    live_line = read_all(g_live_dir + "/overlay.txt");
    g_live_json = live_json;
    g_live_line = live_line;
  }
  ((PFN_vkDestroySwapchainKHR)gdpa(dev, "vkDestroySwapchainKHR"))(dev, sc, nullptr);
  ((PFN_vkDestroyDevice)gdpa(dev, "vkDestroyDevice"))(dev, nullptr);
  ((PFN_vkDestroyInstance)gipa(inst, "vkDestroyInstance"))(inst, nullptr);
  if (g_live) {
    // Al cerrar el juego (DestroyDevice) la lectura desaparece.
    FILE* f = fopen((g_live_dir + "/overlay.txt").c_str(), "rb");
    CHECK(f == nullptr);
    if (f) fclose(f);
  }
}


int main() {
  for (uint32_t n = 1; n <= 4; n++) run(n, true);
  for (uint32_t n = 1; n <= 4; n++) run(n, false);
  // El caso de los 90 FPS: un juego que si llega a 90 no debe caer a ritmo de 45.
  run(1, true, 8'000'000);
  run(1, false, 8'000'000);
  run(3, true, 20'000'000);
  // El caso de RE4: 25 ms por frame (cabe de sobra en 33,33) pero con latencia 1.
  printf("RE4 simulado (CPU 20 ms + GPU 25 ms por frame, meta 33,33 ms):\n");
  g_queue_mode = false; run(3, true, 20'000'000, 1, 25'000'000); int bad_normal = g_bad_last;
  g_queue_mode = true;  run(3, true, 20'000'000, 3, 25'000'000); int bad_queue = g_bad_last;
  g_queue_mode = false;
  CHECK(bad_queue == 0);
  printf("OK modo cola: %d fuera de la meta (modo normal con latencia 1: %d)\n", bad_queue, bad_normal);
  // Meta = Hz (90 a 90 Hz, 60 a 60 Hz) con un compositor MAILBOX como gamescope: el juego
  // podria ir a 250 FPS (4 ms) y la capa debe dejarlo en un frame por refresco.
  printf("Meta = Hz con compositor MAILBOX (como gamescope):\n");
  g_mailbox = true;
  for (int64_t hz : {90, 60}) {
    kP = int64_t(1e9 / double(hz) + 0.5);
    g_period_env = kP;  // FLATLINE_HZ, como pone el comando de lanzamiento
    run(1, true, 4'000'000);
    run(1, true, 9'000'000, 0, 3'000'000);
    run(1, false, 4'000'000);
    run(1, true);
  }
  g_mailbox = false;
  kP = 11'111'111;

  // Pantalla real algo por debajo de 90 Hz (periodo 11,1115 ms = 89,99676 Hz) con el comando
  // diciendo FLATLINE_HZ=90 (11,111111 ms). La capa debe medir el periodo real al
  // nanosegundo y, en pantalla, cada frame debe durar exactamente N refrescos REALES.
  printf("Pantalla a 89,99676 Hz con FLATLINE_HZ=90 (periodo medido por la capa):\n");
  const int64_t real_P = 11'111'500;
  for (uint32_t n : {3u, 2u, 1u}) {
    kP = real_P;
    g_period_env = 11'111'111;
    g_last_period = 0;
    run(n, true, n == 1 ? 8'000'000 : 20'000'000);
    const int64_t err = g_last_period > real_P ? g_last_period - real_P : real_P - g_last_period;
    printf("   N=%u: periodo medido %.6f ms, real %.6f ms (error %lld ns); meta real %.5f ms\n", n,
           g_last_period / 1e6, real_P / 1e6, (long long)err, n * real_P / 1e6);
    CHECK(err <= 5);
  }
  kP = 11'111'111;
  g_period_env = 0;

  // Lectura en vivo (FLATLINE_LIVE=1): juego a tiempo a 30 FPS en una pantalla de 90 Hz.
  printf("Lectura en vivo:\n");
  g_live = true;
  g_live_dir = "flatline_live_test";
  run(3, true, 20'000'000);
  printf("   overlay.txt: %s\n   live.json: %s", g_live_line.c_str(), g_live_json.c_str());
  CHECK(g_live_line == "33.33333 ms (33.33333-33.33333)");
  CHECK(g_live_json.find("\"goal_ns\": 33333333,") != std::string::npos);
  CHECK(g_live_json.find("\"disp_last_ns\": 33333333,") != std::string::npos);
  CHECK(g_live_json.find("\"below\": 0,") != std::string::npos);
  CHECK(g_live_json.find("\"fps\": 30.") != std::string::npos || g_live_json.find("\"fps\": 29.9") != std::string::npos);
  g_live = false;
#ifdef _WIN32
  _rmdir("flatline_live_test");
#else
  rmdir("flatline_live_test");
#endif

  printf("OK todo\n");
  return 0;
}
