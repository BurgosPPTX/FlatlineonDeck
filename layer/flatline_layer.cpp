// FlatlineonDeck - capa Vulkan de ritmo de frames (v2; meta = Hz desde la v1.5.1, hilo de presentacion
// desde la v1.6 y linea App >= meta desde la v1.7).
//
// Objetivo: que cada frame del juego se quede en pantalla AL MENOS N refrescos
// y nunca menos (con la pantalla a 90 Hz y N=3: 33,33 ms o mas, nunca 11 o 22).
//
// En SteamOS la capa Vulkan de gamescope convierte toda swapchain a MAILBOX y
// hace el "FIFO" dentro del compositor sin bloquear al juego, asi que no se puede
// frenar repitiendo imagenes (v1). Esta version usa la temporizacion de pantalla
// que gamescope ofrece a los juegos (VK_GOOGLE_display_timing):
//
//   1. Lee cuando se mostro de verdad cada frame (vkGetPastPresentationTimingGOOGLE)
//      y con eso conoce la rejilla de refrescos de la pantalla.
//   2. A cada frame le pide al compositor "no lo muestres antes del refresco
//      ultimo + N" (desiredPresentTime). Si el juego llega tarde, se cuenta desde
//      el refresco en que de verdad salio: el siguiente nunca se adelanta.
//   3. Frena al juego en la CPU hasta poco antes de ese refresco, para que no
//      fabrique frames de mas.
//   4. Con FLATLINE_DEBUG=1 escribe cada ~5 s el intervalo real entre frames
//      mostrados (minimo, maximo y cuantos bajaron de la meta).
//
// Si VK_GOOGLE_display_timing no esta disponible, queda solo el paso 3 con un
// temporizador (sin rejilla de pantalla), que tampoco recupera el retraso.
//
// Variables de entorno:
//   FLATLINE_LAYER=1          activa la capa (capa implicita)
//   FLATLINE_INTERVAL=N       refrescos por frame (1-4, por defecto 3)
//   FLATLINE_HZ=90            frecuencia de la pantalla (por defecto la de gamescope, o 90)
//   FLATLINE_MODE=timer       fuerza el modo de respaldo (sin display timing)
//   FLATLINE_QUEUE=1          modo cola: el juego prepara frames por adelantado y la capa
//                             solo marca a que hora sale cada uno (mas margen, mas retraso)
//   FLATLINE_THREAD=1         hilo de presentacion (experimental): el juego entrega el frame y
//                             sigue; un hilo de la capa lo suelta a gamescope en su refresco
//   FLATLINE_APP=0            desactiva la regla de la linea App (puente de GPU)
//   FLATLINE_LIVE=1           lectura en vivo: cada ~0,5 s deja sus medidas (ms con 5 decimales)
//                             en $HOME/.cache/flatlineondeck/ para el plugin y la grafica
//   FLATLINE_DEBUG=1          mensajes [flatline] en stderr
//   DISABLE_FLATLINE_LAYER=1  la desactiva aunque este instalada

#include <vulkan/vk_layer.h>
#include <vulkan/vulkan.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#ifdef _WIN32  // solo para compilar las pruebas en Windows
#include <direct.h>
#include <process.h>
#define getpid _getpid
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

#define FL_EXPORT extern "C" __attribute__((visibility("default")))

namespace {

constexpr const char* kTimingExt = VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME;
int64_t g_spin_ns = 500'000;                    // ultimos 0,5 ms en espera activa
constexpr uint32_t kStatsEvery = 450;           // ~5 s a 90 Hz

// ------------------------------------------------------------------ reloj

int64_t real_now_ns() {
  timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return int64_t(ts.tv_sec) * 1'000'000'000 + ts.tv_nsec;
}

void real_sleep_until(int64_t t) {
  for (;;) {
    int64_t left = t - real_now_ns();
    if (left <= 0) return;
    if (left > g_spin_ns) {
      int64_t s = left - g_spin_ns;
      timespec ts{time_t(s / 1'000'000'000), long(s % 1'000'000'000)};
      nanosleep(&ts, nullptr);
    }
    // espera activa el ultimo tramo: nanosleep puede pasarse ~50-100 us
  }
}

// Sustituibles en las pruebas.
int64_t (*g_now)() = real_now_ns;
void (*g_sleep_until)(int64_t) = real_sleep_until;

// ------------------------------------------------------------------ config

uint32_t g_interval = 3;
int64_t g_period_env = 0;  // ns, 0 = no indicado
bool g_force_timer = false;
bool g_queue_mode = false;      // modo cola: no frenar al juego, solo marcar la hora de cada frame
bool g_thread = false;          // hilo de presentacion (FLATLINE_THREAD=1)
bool g_app_rule = true;         // linea App >= meta (FLATLINE_APP=0 la desactiva)
bool g_debug = false;
// Lectura en vivo (FLATLINE_LIVE=1): cada ~0,5 s la capa deja sus medidas en
// $HOME/.cache/flatlineondeck/ (live-<pid>.json para el panel del plugin y overlay.txt,
// una linea, para la grafica de Steam con exec=cat).
bool g_live = false;
std::string g_live_dir;
constexpr int64_t kLiveEveryNs = 500'000'000;

void load_config() {
  static bool done = false;
  if (done) return;
  done = true;
  if (const char* v = getenv("FLATLINE_INTERVAL")) {
    long n = strtol(v, nullptr, 10);
    if (n >= 1 && n <= 4) g_interval = uint32_t(n);
  }
  if (const char* v = getenv("FLATLINE_HZ")) {
    double hz = strtod(v, nullptr);
    if (hz >= 20 && hz <= 360) g_period_env = int64_t(1e9 / hz + 0.5);
  }
  if (const char* v = getenv("FLATLINE_MODE")) g_force_timer = !strcmp(v, "timer");
  if (const char* v = getenv("FLATLINE_QUEUE")) g_queue_mode = v[0] == '1';
  if (const char* v = getenv("FLATLINE_THREAD")) g_thread = v[0] == '1';
  if (const char* v = getenv("FLATLINE_APP")) g_app_rule = v[0] != '0';
  if (const char* v = getenv("FLATLINE_DEBUG")) g_debug = v[0] == '1';
  if (const char* v = getenv("FLATLINE_LIVE")) {
    const char* home = getenv("HOME");
    if (v[0] == '1' && home && home[0]) {
      g_live = true;
      g_live_dir = std::string(home) + "/.cache/flatlineondeck";
    }
  }
  if (g_debug)
    fprintf(stderr, "[flatline] capa v2 cargada: %u refrescos por frame%s\n", g_interval,
            g_thread ? ", hilo de presentacion" : "");
}

#define LOG(...)                                  \
  do {                                            \
    if (g_debug) {                                \
      fprintf(stderr, "[flatline] " __VA_ARGS__); \
      fputc('\n', stderr);                        \
    }                                             \
  } while (0)

// ------------------------------------------------------------- dispatch

template <typename T>
void* dkey(T handle) { return *reinterpret_cast<void**>(handle); }

template <typename T>
uint64_t h64(T handle) {
  uint64_t v = 0;
  static_assert(sizeof(T) == sizeof(uint64_t), "handle no dispatchable: 64 bits tambien en 32 bits");
  memcpy(&v, &handle, sizeof(v));
  return v;
}

struct InstanceData {
  VkInstance instance;
  PFN_vkGetInstanceProcAddr gipa;
  PFN_vkDestroyInstance DestroyInstance;
  PFN_vkEnumerateDeviceExtensionProperties EnumerateDeviceExtensionProperties;
};

struct DeviceData {
  VkDevice device;
  PFN_vkGetDeviceProcAddr gdpa;
  PFN_vkDestroyDevice DestroyDevice;
  PFN_vkCreateSwapchainKHR CreateSwapchainKHR;
  PFN_vkDestroySwapchainKHR DestroySwapchainKHR;
  PFN_vkQueuePresentKHR QueuePresentKHR;
  PFN_vkGetRefreshCycleDurationGOOGLE GetRefreshCycleDurationGOOGLE = nullptr;
  PFN_vkGetPastPresentationTimingGOOGLE GetPastPresentationTimingGOOGLE = nullptr;
  bool timing = false;  // VK_GOOGLE_display_timing activado por la capa
  // Solo con el hilo de presentacion: Vulkan exige que una cola no se use desde dos
  // hilos a la vez, asi que todo lo que toca las colas del dispositivo pasa por qlock.
  PFN_vkQueueSubmit QueueSubmit = nullptr;
  PFN_vkQueueSubmit2 QueueSubmit2 = nullptr;
  PFN_vkQueueSubmit2 QueueSubmit2KHR = nullptr;
  PFN_vkQueueBindSparse QueueBindSparse = nullptr;
  PFN_vkQueueWaitIdle QueueWaitIdle = nullptr;
  PFN_vkDeviceWaitIdle DeviceWaitIdle = nullptr;
  PFN_vkAcquireNextImageKHR AcquireNextImageKHR = nullptr;
  PFN_vkAcquireNextImage2KHR AcquireNextImage2KHR = nullptr;
  std::mutex qlock;
  // Puente de GPU para la linea App (ver "linea App" mas abajo).
  PFN_vkCreateSemaphore CreateSemaphore = nullptr;
  PFN_vkDestroySemaphore DestroySemaphore = nullptr;
  PFN_vkCreateFence CreateFence = nullptr;
  PFN_vkDestroyFence DestroyFence = nullptr;
  PFN_vkResetFences ResetFences = nullptr;
  PFN_vkGetFenceStatus GetFenceStatus = nullptr;
  PFN_vkWaitForFences WaitForFences = nullptr;
  bool bridge = false;
  // Semaforos y fences de swapchains ya destruidas: se borran con el dispositivo (el
  // ultimo present aun podria estar esperando a su semaforo).
  std::vector<VkSemaphore> grave_sems;
  std::vector<VkFence> grave_fences;
};

struct Swapchain {
  DeviceData* dev = nullptr;
  VkSwapchainKHR handle = VK_NULL_HANDLE;
  int64_t period = 0;          // ns por refresco
  int64_t anchor = 0;          // un instante de refresco real conocido (0 = ninguno)
  int64_t next_min = 0;        // el proximo frame no puede salir antes de esto
  uint32_t present_id = 0;     // ultimo id enviado
  uint32_t seen_id = 0;        // ultimo id del que gamescope confirmo que se mostro
  int64_t seen_actual = 0;     // cuando se mostro ese frame
  // N=1 (meta = Hz): margen con el que se suelta cada frame antes de su refresco, y
  // refresco que se le asigno a cada frame (por present_id) para ajustar el margen.
  int64_t lead = 0;
  int64_t slot_target[64] = {};
  // Linea App: hora de la ultima entrega a gamescope (frame ya terminado en la GPU), el
  // puente de GPU de cada imagen y el calibrado del periodo real de la pantalla.
  int64_t app_prev = 0;
  std::vector<VkSemaphore> br_sem;
  std::vector<VkFence> br_fence;
  std::vector<uint8_t> br_busy;
  int64_t cal_t0 = 0;
  // estadisticas de frames mostrados (con display timing)
  int64_t last_actual = 0;
  uint32_t n = 0, below = 0, late = 0;
  int64_t min_iv = INT64_MAX, max_iv = 0;
  // estadisticas de las entregas a gamescope: con el puente de GPU, es lo que marca la
  // linea App del overlay (mas el error del propio gamescope al anotarlo)
  int64_t app_last = 0;
  int64_t app_min = INT64_MAX, app_max = 0;
  uint32_t app_n = 0, app_below = 0;
  // Lectura en vivo (FLATLINE_LIVE=1): ventana de ~0,5 s. read_feedback prepara el texto y
  // live_flush lo escribe despues de entregar el frame, fuera de los candados.
  int64_t w_start = 0;
  uint32_t w_frames = 0, w_below = 0, w_late = 0;
  int64_t w_last = 0, w_min = INT64_MAX, w_max = 0;
  int64_t wa_last = 0, wa_min = INT64_MAX, wa_max = 0;
  uint32_t wa_n = 0, wa_below = 0;
  std::string live_json, live_line;
  bool live_ready = false;
  bool logged_mode = false;
  // Hilo de presentacion (FLATLINE_THREAD=1): como mucho un frame en espera.
  std::mutex sclock;            // la swapchain no se usa desde dos hilos a la vez (present/acquire)
  std::mutex m;                 // protege lo de abajo
  std::condition_variable cv;
  bool has_pending = false, stop = false;
  VkQueue p_queue = VK_NULL_HANDLE;
  uint32_t p_image = 0;
  std::vector<VkSemaphore> p_waits;
  bool p_has_id = false;
  uint64_t p_id = 0;            // VkPresentIdKHR del juego, si lo trae
  int64_t p_arrival = 0;
  VkSemaphore p_bsem = VK_NULL_HANDLE;  // semaforo del puente de GPU, si lo hay
  VkResult deferred = VK_SUCCESS;  // resultado del ultimo present del hilo, para el juego
  std::thread th;
};

std::mutex g_lock;
std::unordered_map<void*, InstanceData*> g_instances;
std::unordered_map<void*, DeviceData*> g_devices;
std::unordered_map<uint64_t, Swapchain*> g_swapchains;

InstanceData* instance_of(void* k) {
  std::lock_guard<std::mutex> l(g_lock);
  auto it = g_instances.find(k);
  return it == g_instances.end() ? nullptr : it->second;
}

DeviceData* device_of(void* k) {
  std::lock_guard<std::mutex> l(g_lock);
  auto it = g_devices.find(k);
  return it == g_devices.end() ? nullptr : it->second;
}

Swapchain* swapchain_of(VkSwapchainKHR sc) {
  std::lock_guard<std::mutex> l(g_lock);
  auto it = g_swapchains.find(h64(sc));
  return it == g_swapchains.end() ? nullptr : it->second;
}

bool chain_has(const void* p, VkStructureType t) {
  for (auto* s = static_cast<const VkBaseInStructure*>(p); s; s = s->pNext)
    if (s->sType == t) return true;
  return false;
}

void present_thread(Swapchain* sc);
void flush_pending(Swapchain* sc);
void stop_thread(Swapchain* sc);
void bury_bridge(DeviceData* d, Swapchain* sc);
void live_remove();

std::vector<Swapchain*> swapchains_of(DeviceData* d) {
  std::vector<Swapchain*> out;
  std::lock_guard<std::mutex> l(g_lock);
  for (auto& kv : g_swapchains)
    if (kv.second->dev == d) out.push_back(kv.second);
  return out;
}

// ------------------------------------------------------------- instancia

VKAPI_ATTR VkResult VKAPI_CALL layer_CreateInstance(const VkInstanceCreateInfo* info,
                                                    const VkAllocationCallbacks* alloc,
                                                    VkInstance* out) {
  load_config();
  auto* link = (VkLayerInstanceCreateInfo*)info->pNext;
  while (link && !(link->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO &&
                   link->function == VK_LAYER_LINK_INFO))
    link = (VkLayerInstanceCreateInfo*)link->pNext;
  if (!link) return VK_ERROR_INITIALIZATION_FAILED;

  PFN_vkGetInstanceProcAddr gipa = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
  link->u.pLayerInfo = link->u.pLayerInfo->pNext;
  auto create = (PFN_vkCreateInstance)gipa(VK_NULL_HANDLE, "vkCreateInstance");
  VkResult res = create(info, alloc, out);
  if (res != VK_SUCCESS) return res;

  auto* d = new InstanceData();
  d->instance = *out;
  d->gipa = gipa;
  d->DestroyInstance = (PFN_vkDestroyInstance)gipa(*out, "vkDestroyInstance");
  d->EnumerateDeviceExtensionProperties = (PFN_vkEnumerateDeviceExtensionProperties)gipa(
      *out, "vkEnumerateDeviceExtensionProperties");
  std::lock_guard<std::mutex> l(g_lock);
  g_instances[dkey(*out)] = d;
  return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL layer_DestroyInstance(VkInstance instance,
                                                 const VkAllocationCallbacks* alloc) {
  InstanceData* d = instance_of(dkey(instance));
  if (!d) return;
  d->DestroyInstance(instance, alloc);
  std::lock_guard<std::mutex> l(g_lock);
  g_instances.erase(dkey(instance));
  delete d;
}

// --------------------------------------------------------------- device

bool next_supports_timing(InstanceData* inst, VkPhysicalDevice phys) {
  if (!inst->EnumerateDeviceExtensionProperties) return false;
  uint32_t n = 0;
  if (inst->EnumerateDeviceExtensionProperties(phys, nullptr, &n, nullptr) != VK_SUCCESS) return false;
  std::vector<VkExtensionProperties> exts(n);
  if (inst->EnumerateDeviceExtensionProperties(phys, nullptr, &n, exts.data()) != VK_SUCCESS) return false;
  for (auto& e : exts)
    if (!strcmp(e.extensionName, kTimingExt)) return true;
  return false;
}

VKAPI_ATTR VkResult VKAPI_CALL layer_CreateDevice(VkPhysicalDevice phys,
                                                  const VkDeviceCreateInfo* info,
                                                  const VkAllocationCallbacks* alloc,
                                                  VkDevice* out) {
  InstanceData* inst = instance_of(dkey(phys));
  auto* link = (VkLayerDeviceCreateInfo*)info->pNext;
  while (link && !(link->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO &&
                   link->function == VK_LAYER_LINK_INFO))
    link = (VkLayerDeviceCreateInfo*)link->pNext;
  if (!link || !inst) return VK_ERROR_INITIALIZATION_FAILED;

  PFN_vkGetInstanceProcAddr gipa = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
  PFN_vkGetDeviceProcAddr gdpa = link->u.pLayerInfo->pfnNextGetDeviceProcAddr;
  link->u.pLayerInfo = link->u.pLayerInfo->pNext;
  auto create = (PFN_vkCreateDevice)gipa(inst->instance, "vkCreateDevice");

  // Activar VK_GOOGLE_display_timing si lo ofrece lo que hay por debajo (la capa
  // de gamescope) y el juego no lo pidio ya.
  std::vector<const char*> exts(info->ppEnabledExtensionNames,
                                info->ppEnabledExtensionNames + info->enabledExtensionCount);
  bool already = false;
  for (const char* e : exts)
    if (!strcmp(e, kTimingExt)) already = true;
  bool timing = !g_force_timer && (already || next_supports_timing(inst, phys));
  if (timing && !already) exts.push_back(kTimingExt);
  VkDeviceCreateInfo ci = *info;
  ci.enabledExtensionCount = uint32_t(exts.size());
  ci.ppEnabledExtensionNames = exts.data();

  VkResult res = create(phys, &ci, alloc, out);
  if (res != VK_SUCCESS && timing && !already) {
    LOG("el driver rechazo %s (%d); modo temporizador", kTimingExt, res);
    timing = false;
    res = create(phys, info, alloc, out);
  }
  if (res != VK_SUCCESS) return res;

  auto* d = new DeviceData();
  d->device = *out;
  d->gdpa = gdpa;
#define LOAD(fn) d->fn = (PFN_vk##fn)gdpa(*out, "vk" #fn)
  LOAD(DestroyDevice);
  LOAD(CreateSwapchainKHR);
  LOAD(DestroySwapchainKHR);
  LOAD(QueuePresentKHR);
  LOAD(QueueSubmit);
  LOAD(CreateSemaphore);
  LOAD(DestroySemaphore);
  LOAD(CreateFence);
  LOAD(DestroyFence);
  LOAD(ResetFences);
  LOAD(GetFenceStatus);
  LOAD(WaitForFences);
  // Solo con el hilo de presentacion: esperar a la GPU en el hilo del juego le quitaria FPS.
  d->bridge = g_app_rule && g_thread && d->QueueSubmit && d->CreateSemaphore && d->DestroySemaphore &&
              d->CreateFence && d->DestroyFence && d->ResetFences && d->GetFenceStatus && d->WaitForFences;
  if (timing) {
    LOAD(GetRefreshCycleDurationGOOGLE);
    LOAD(GetPastPresentationTimingGOOGLE);
  }
  if (g_thread) {
    LOAD(QueueBindSparse);
    LOAD(QueueWaitIdle);
    LOAD(DeviceWaitIdle);
    LOAD(AcquireNextImageKHR);
    LOAD(AcquireNextImage2KHR);
    d->QueueSubmit2 = (PFN_vkQueueSubmit2)gdpa(*out, "vkQueueSubmit2");
    d->QueueSubmit2KHR = (PFN_vkQueueSubmit2)gdpa(*out, "vkQueueSubmit2KHR");
  }
#undef LOAD
  d->timing = timing && d->GetRefreshCycleDurationGOOGLE && d->GetPastPresentationTimingGOOGLE;
  LOG("display timing de gamescope: %s", d->timing ? "si" : "no (modo temporizador)");

  std::lock_guard<std::mutex> l(g_lock);
  g_devices[dkey(*out)] = d;
  return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL layer_DestroyDevice(VkDevice device, const VkAllocationCallbacks* alloc) {
  DeviceData* d = device_of(dkey(device));
  if (!d) return;
  if (g_thread) for (Swapchain* sc : swapchains_of(d)) stop_thread(sc);
  for (Swapchain* sc : swapchains_of(d)) bury_bridge(d, sc);
  for (VkSemaphore s : d->grave_sems) d->DestroySemaphore(device, s, nullptr);
  for (VkFence f : d->grave_fences) d->DestroyFence(device, f, nullptr);
  live_remove();
  d->DestroyDevice(device, alloc);
  std::lock_guard<std::mutex> l(g_lock);
  g_devices.erase(dkey(device));
  delete d;
}

// ------------------------------------------------------------ swapchain

VKAPI_ATTR VkResult VKAPI_CALL layer_CreateSwapchainKHR(VkDevice device,
                                                        const VkSwapchainCreateInfoKHR* info,
                                                        const VkAllocationCallbacks* alloc,
                                                        VkSwapchainKHR* out) {
  DeviceData* d = device_of(dkey(device));
  // FIFO: cada frame se muestra al menos un refresco (gamescope lo aplica en el compositor).
  VkSwapchainCreateInfoKHR ci = *info;
  ci.presentMode = VK_PRESENT_MODE_FIFO_KHR;
  // La swapchain vieja (al cambiar de resolucion) no puede tener un frame en espera.
  Swapchain* old = info->oldSwapchain ? swapchain_of(info->oldSwapchain) : nullptr;
  if (old && g_thread) flush_pending(old);
  std::unique_lock<std::mutex> old_lock;
  if (old && g_thread) old_lock = std::unique_lock<std::mutex>(old->sclock);
  VkResult res = d->CreateSwapchainKHR(device, &ci, alloc, out);
  if (res != VK_SUCCESS) res = d->CreateSwapchainKHR(device, info, alloc, out);
  if (old_lock) old_lock.unlock();
  if (res != VK_SUCCESS) return res;

  auto* sc = new Swapchain();
  sc->dev = d;
  sc->handle = *out;
  sc->period = g_period_env ? g_period_env : int64_t(1e9 / 90 + 0.5);
  if (!g_period_env && d->timing) {
    VkRefreshCycleDurationGOOGLE rc{};
    if (d->GetRefreshCycleDurationGOOGLE(device, *out, &rc) == VK_SUCCESS && rc.refreshDuration > 2'000'000)
      sc->period = int64_t(rc.refreshDuration);
  }
  LOG("swapchain %ux%u, refresco %.5f ms, meta %.5f ms", ci.imageExtent.width, ci.imageExtent.height,
      sc->period / 1e6, sc->period * g_interval / 1e6);
  if (g_thread) sc->th = std::thread(present_thread, sc);
  std::lock_guard<std::mutex> l(g_lock);
  g_swapchains[h64(*out)] = sc;
  return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL layer_DestroySwapchainKHR(VkDevice device, VkSwapchainKHR swapchain,
                                                     const VkAllocationCallbacks* alloc) {
  DeviceData* d = device_of(dkey(device));
  if (Swapchain* sc = swapchain_of(swapchain)) {
    stop_thread(sc);  // entrega el frame en espera y para el hilo
    bury_bridge(d, sc);
    std::lock_guard<std::mutex> l(g_lock);
    g_swapchains.erase(h64(swapchain));
    delete sc;
  }
  d->DestroySwapchainKHR(device, swapchain, alloc);
}

// Periodo real de la pantalla, medido con los refrescos que informa gamescope. Con la regla
// de la linea App (entre dos entregas, al menos N periodos), un periodo nominal un poco
// mas largo que el real (FLATLINE_HZ=90 con la pantalla a 90,02 Hz) haria que las entregas
// se fueran retrasando respecto a la pantalla hasta perder un refresco.
void calibrate_period(Swapchain* sc, int64_t actual) {
  if (!sc->cal_t0 || actual <= sc->cal_t0) {
    sc->cal_t0 = actual;
    return;
  }
  const int64_t span = actual - sc->cal_t0;
  if (span < 2'000'000'000) return;  // al menos 2 s para que el error sea de nanosegundos
  const int64_t k = (span + sc->period / 2) / sc->period;
  const int64_t est = k > 0 ? span / k : 0;
  const int64_t diff = est > sc->period ? est - sc->period : sc->period - est;
  if (est > 0 && diff * 200 < sc->period) {
    if (diff > 1000) LOG("periodo real de la pantalla: %.6f ms", est / 1e6);
    sc->period = est;
  } else {
    sc->cal_t0 = actual;  // cambio la frecuencia: medir de nuevo
  }
}

// ------------------------------------------------------- lectura en vivo
//
// FLATLINE_LIVE=1. Cada ~0,5 s la capa resume lo que midio (frames mostrados segun gamescope
// y, con el puente de GPU, sus entregas, que son la linea App) y lo deja en
// $HOME/.cache/flatlineondeck/: live-<pid>.json para el panel del plugin y overlay.txt (una
// linea) para la grafica de Steam (exec=cat). El home es el mismo dentro y fuera del
// contenedor de Proton. El texto se prepara al leer los tiempos y se escribe despues de
// entregar el frame, fuera de los candados, para no tocar el ritmo.

std::mutex g_live_lock;  // live_json/live_line: los prepara un hilo y los escribe otro

void live_prepare(Swapchain* sc, int64_t goal) {
  const int64_t now = g_now();
  if (!sc->w_start) {
    sc->w_start = now;
    return;
  }
  if (now - sc->w_start < kLiveEveryNs || !sc->w_frames) return;
  const double secs = double(now - sc->w_start) / 1e9;
  const bool app = sc->dev->bridge && sc->wa_n;
  const long long amin = app ? (long long)sc->wa_min : 0, amax = app ? (long long)sc->wa_max : 0;
  char json[1024], line[192];
  snprintf(json, sizeof json,
           "{\"n\": %u, \"period_ns\": %lld, \"goal_ns\": %lld, \"hz\": %.5f, \"fps\": %.3f, "
           "\"frames\": %u, \"disp_last_ns\": %lld, \"disp_min_ns\": %lld, \"disp_max_ns\": %lld, "
           "\"below\": %u, \"late\": %u, \"thread\": %s, \"queue\": %s, \"app\": %s, "
           "\"app_last_ns\": %lld, \"app_min_ns\": %lld, \"app_max_ns\": %lld, \"app_below\": %u}\n",
           g_interval, (long long)sc->period, (long long)goal, 1e9 / double(sc->period),
           sc->w_frames / secs, sc->w_frames, (long long)sc->w_last, (long long)sc->w_min,
           (long long)sc->w_max, sc->w_below, sc->w_late, g_thread ? "true" : "false",
           g_queue_mode ? "true" : "false", app ? "true" : "false", app ? (long long)sc->wa_last : 0LL,
           amin, amax, app ? sc->wa_below : 0u);
  if (app)
    snprintf(line, sizeof line, "%.5f ms (%.5f-%.5f) | App %.5f ms", sc->w_last / 1e6, sc->w_min / 1e6,
             sc->w_max / 1e6, sc->wa_last / 1e6);
  else
    snprintf(line, sizeof line, "%.5f ms (%.5f-%.5f)", sc->w_last / 1e6, sc->w_min / 1e6, sc->w_max / 1e6);
  {
    std::lock_guard<std::mutex> l(g_live_lock);
    sc->live_json = json;
    sc->live_line = line;
    sc->live_ready = true;
  }
  sc->w_start = now;
  sc->w_frames = sc->w_below = sc->w_late = 0;
  sc->w_min = INT64_MAX;
  sc->w_max = 0;
  sc->wa_n = sc->wa_below = 0;
  sc->wa_min = INT64_MAX;
  sc->wa_max = 0;
}

void make_dir(const std::string& path) {
#ifdef _WIN32
  _mkdir(path.c_str());
#else
  mkdir(path.c_str(), 0755);
#endif
}

// Escribe y renombra: quien lea el archivo nunca ve uno a medias.
bool write_file_atomic(const std::string& path, const std::string& text) {
  const std::string tmp = path + ".tmp";
  FILE* f = fopen(tmp.c_str(), "wb");
  if (!f) return false;
  const bool ok = fwrite(text.data(), 1, text.size(), f) == text.size();
  if (fclose(f) != 0 || !ok) {
    remove(tmp.c_str());
    return false;
  }
#ifdef _WIN32
  remove(path.c_str());  // en Windows rename no sustituye (solo se usa en las pruebas)
#endif
  return rename(tmp.c_str(), path.c_str()) == 0;
}

std::string live_json_path() { return g_live_dir + "/live-" + std::to_string(getpid()) + ".json"; }

void live_flush(Swapchain* sc) {
  if (!g_live || !sc) return;
  std::string json, line;
  {
    std::lock_guard<std::mutex> l(g_live_lock);
    if (!sc->live_ready) return;
    sc->live_ready = false;
    json = sc->live_json;
    line = sc->live_line;
  }
  make_dir(g_live_dir.substr(0, g_live_dir.rfind('/')));  // $HOME/.cache
  make_dir(g_live_dir);
  write_file_atomic(live_json_path(), json);
  write_file_atomic(g_live_dir + "/overlay.txt", line);
}

// Al cerrar el juego: que la grafica y el panel no sigan mostrando la ultima lectura.
void live_remove() {
  if (!g_live) return;
  remove(live_json_path().c_str());
  remove((g_live_dir + "/overlay.txt").c_str());
}

// Lee los frames ya mostrados: fija la rejilla de refrescos y saca estadisticas.
void read_feedback(Swapchain* sc) {
  DeviceData* d = sc->dev;
  uint32_t n = 0;
  if (d->GetPastPresentationTimingGOOGLE(d->device, sc->handle, &n, nullptr) != VK_SUCCESS || !n) return;
  std::vector<VkPastPresentationTimingGOOGLE> past(n);
  if (d->GetPastPresentationTimingGOOGLE(d->device, sc->handle, &n, past.data()) != VK_SUCCESS) return;
  const int64_t goal = sc->period * g_interval;
  for (uint32_t i = 0; i < n; i++) {
    int64_t actual = int64_t(past[i].actualPresentTime);
    if (actual <= 0) continue;
    sc->anchor = actual;
    calibrate_period(sc, actual);
    if (past[i].presentID >= sc->seen_id) {
      sc->seen_id = past[i].presentID;
      sc->seen_actual = actual;
    }
    // desiredPresentTime = refresco pedido - P/2: salio tarde si paso de ese refresco
    if (past[i].desiredPresentTime && actual > int64_t(past[i].desiredPresentTime) + sc->period) {
      sc->late++;
      sc->w_late++;
    }
    // N=1: el frame no pide hora (sale lo antes posible), pero la capa le asigno un refresco.
    // Si salio despues, la GPU necesita mas margen: soltar los frames un poco antes.
    if (g_interval == 1 && !past[i].desiredPresentTime) {
      int64_t want = sc->slot_target[past[i].presentID % 64];
      if (want && actual > want + sc->period / 2) {
        sc->late++;
        sc->w_late++;
        const int64_t max_lead = sc->period - sc->period / 8;
        if (sc->lead < max_lead) {
          sc->lead += sc->period / 8;
          if (sc->lead > max_lead) sc->lead = max_lead;
          LOG("frame tarde con 1 refresco por frame: margen %.2f ms", sc->lead / 1e6);
        }
      }
    }
    if (sc->last_actual && actual > sc->last_actual) {
      int64_t iv = actual - sc->last_actual;
      if (iv < sc->min_iv) sc->min_iv = iv;
      if (iv > sc->max_iv) sc->max_iv = iv;
      if (iv < goal - sc->period / 2) sc->below++;
      sc->n++;
      sc->w_last = iv;
      if (iv < sc->w_min) sc->w_min = iv;
      if (iv > sc->w_max) sc->w_max = iv;
      if (iv < goal - sc->period / 2) sc->w_below++;
      sc->w_frames++;
    }
    sc->last_actual = actual;
  }
  if (g_live) live_prepare(sc, goal);
  if (g_debug && sc->n >= kStatsEvery) {
    // 5 decimales: la meta es N refrescos del periodo REAL de la pantalla, medido en
    // nanosegundos (calibrate_period), no el nominal de FLATLINE_HZ.
    LOG("pantalla: %u frames, minimo %.5f ms, maximo %.5f ms, meta %.5f ms, por debajo de la meta: %u, "
        "llegaron tarde (GPU/CPU): %u, refresco real %.5f ms (%.3f Hz)", sc->n, sc->min_iv / 1e6,
        sc->max_iv / 1e6, goal / 1e6, sc->below, sc->late, sc->period / 1e6, 1e9 / double(sc->period));
    sc->n = sc->below = sc->late = 0;
    sc->min_iv = INT64_MAX;
    sc->max_iv = 0;
    if (d->bridge && sc->app_n) {
      LOG("linea App (entregas de la capa): %u frames, minimo %.5f ms, maximo %.5f ms, meta %.5f ms, "
          "mas de 0,001 ms por debajo: %u", sc->app_n, sc->app_min / 1e6, sc->app_max / 1e6, goal / 1e6,
          sc->app_below);
    }
    sc->app_n = sc->app_below = 0;
    sc->app_min = INT64_MAX;
    sc->app_max = 0;
  }
}


// ------------------------------------------------------------- linea App
//
// Gamescope mide la linea App (app_frametime del overlay) cuando cada frame queda LISTO:
// cuando termina su trabajo de GPU, o al recibirlo si ya habia terminado
// (commit_t::Signal -> mangoapp_nudge_app_frame). Si la capa entrega el frame a tiempo
// pero la GPU lo termina 2 ms despues, la linea App marca 35,3 ms y el siguiente, que
// termina a su hora, 31,3 ms, aunque en pantalla los dos duren 33,33. Por eso:
//   1. Puente: justo detras del frame en la cola va un envio vacio que espera a los
//      semaforos del juego y senala un semaforo y una fence de la capa.
//   2. Antes de entregar el frame a gamescope, la capa espera a esa fence: el frame llega
//      terminado y la hora de la linea App es la de la entrega.
//   3. Entre dos entregas pasa siempre al menos la meta (N periodos reales). Si un frame
//      termina tarde, se entrega tarde y los siguientes no se adelantan: la linea App sube
//      ese frame, pero nunca baja de la meta.
// Solo con el hilo de presentacion (FLATLINE_THREAD=1): el que espera a la GPU es el hilo
// de la capa y el juego sigue trabajando. Esperar en el hilo del juego (modo normal)
// pondria su CPU y su GPU en serie: en la simulacion, 30 -> 25 FPS y 90 -> 72 FPS.

// Entrega "tarde" (el juego o la GPU llegaron despues de la hora prevista): la linea App
// cuenta desde la hora real de entrega. Por debajo de esto es el error del despertar.
constexpr int64_t kLateNs = 20'000;

int64_t app_goal(const Swapchain* sc) { return sc->period * int64_t(g_interval); }

// Hora minima de la proxima entrega para que la linea App no baje de la meta.
int64_t app_floor(const Swapchain* sc) {
  return g_app_rule && g_thread && sc->app_prev ? sc->app_prev + app_goal(sc) : 0;
}

// Apunta la entrega que acaba de hacerse: "planned" era la hora prevista. Si se entrego
// mas tarde (juego o GPU tarde), cuenta la hora real; si no, la prevista, para que el
// error del despertar (microsegundos) no se acumule.
void app_mark(Swapchain* sc, int64_t planned) {
  const int64_t now = g_now();
  sc->app_prev = now - planned > kLateNs ? now : planned;
  if (sc->app_last && now > sc->app_last) {
    const int64_t iv = now - sc->app_last;
    if (iv < sc->app_min) sc->app_min = iv;
    if (iv > sc->app_max) sc->app_max = iv;
    if (iv < app_goal(sc) - 1'000) sc->app_below++;  // mas de 0,001 ms por debajo
    sc->app_n++;
    sc->wa_last = iv;
    if (iv < sc->wa_min) sc->wa_min = iv;
    if (iv > sc->wa_max) sc->wa_max = iv;
    if (iv < app_goal(sc) - 1'000) sc->wa_below++;
    sc->wa_n++;
  }
  sc->app_last = now;
}

// Envia el puente de GPU del frame de la imagen "image". Devuelve el semaforo que debe
// esperar el present (ya no los del juego), o VK_NULL_HANDLE si no se pudo.
VkSemaphore bridge_submit(DeviceData* d, Swapchain* sc, VkQueue q, uint32_t image, uint32_t n,
                          const VkSemaphore* waits) {
  if (!d->bridge || image >= 64) return VK_NULL_HANDLE;
  if (sc->br_sem.size() <= image) {
    sc->br_sem.resize(image + 1, VK_NULL_HANDLE);
    sc->br_fence.resize(image + 1, VK_NULL_HANDLE);
    sc->br_busy.resize(image + 1, 0);
  }
  VkSemaphore& sem = sc->br_sem[image];
  VkFence& fence = sc->br_fence[image];
  if (!sem) {
    VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (d->CreateSemaphore(d->device, &si, nullptr, &sem) != VK_SUCCESS) {
      sem = VK_NULL_HANDLE;
      return VK_NULL_HANDLE;
    }
    if (d->CreateFence(d->device, &fi, nullptr, &fence) != VK_SUCCESS) {
      d->DestroySemaphore(d->device, sem, nullptr);
      sem = VK_NULL_HANDLE;
      fence = VK_NULL_HANDLE;
      return VK_NULL_HANDLE;
    }
  } else if (sc->br_busy[image]) {
    // La imagen se volvio a adquirir, asi que su present anterior ya consumio el semaforo;
    // la fence ya se espero antes de ese present.
    if (d->WaitForFences(d->device, 1, &fence, VK_TRUE, 1'000'000'000ull) != VK_SUCCESS) return VK_NULL_HANDLE;
    d->ResetFences(d->device, 1, &fence);
    sc->br_busy[image] = 0;
  }
  VkPipelineStageFlags stages[16];
  std::vector<VkPipelineStageFlags> more;
  VkPipelineStageFlags* st = stages;
  if (n > 16) {
    more.assign(n, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    st = more.data();
  } else {
    for (uint32_t i = 0; i < n; i++) stages[i] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
  }
  VkSubmitInfo s{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, n, waits, st, 0, nullptr, 1, &sem};
  if (d->QueueSubmit(q, 1, &s, fence) != VK_SUCCESS) return VK_NULL_HANDLE;
  sc->br_busy[image] = 1;
  return sem;
}

// Espera a que la GPU termine el frame de "image" (como mucho 1 s).
void bridge_wait(DeviceData* d, Swapchain* sc, uint32_t image) {
  VkFence f = sc->br_fence[image];
  if (d->GetFenceStatus(d->device, f) == VK_SUCCESS) return;
  d->WaitForFences(d->device, 1, &f, VK_TRUE, 1'000'000'000ull);
}

// Los semaforos y fences de una swapchain que se destruye se borran con el dispositivo.
void bury_bridge(DeviceData* d, Swapchain* sc) {
  std::lock_guard<std::mutex> l(g_lock);
  for (VkSemaphore s : sc->br_sem)
    if (s) d->grave_sems.push_back(s);
  for (VkFence f : sc->br_fence)
    if (f) d->grave_fences.push_back(f);
  sc->br_sem.clear();
  sc->br_fence.clear();
  sc->br_busy.clear();
}

VkResult present_paced(VkQueue queue, const VkPresentInfoKHR* info) {
  DeviceData* d = device_of(dkey(queue));
  Swapchain* sc = info->swapchainCount == 1 ? swapchain_of(info->pSwapchains[0]) : nullptr;
  if (!sc) return d->QueuePresentKHR(queue, info);

  const int64_t P = sc->period;
  const int64_t goal = P * g_interval;
  // El juego ya usa display timing por su cuenta: no tocamos sus tiempos.
  const bool timing = d->timing && !chain_has(info->pNext, VK_STRUCTURE_TYPE_PRESENT_TIMES_INFO_GOOGLE);
  if (!sc->logged_mode) {
    LOG("ritmo: %s%s", timing ? "rejilla de pantalla (display timing)" : "temporizador",
        timing && g_queue_mode && g_interval > 1 ? ", modo cola" : "");
    sc->logged_mode = true;
  }
  if (timing) read_feedback(sc);
  const int64_t arrival = g_now();

  // Linea App: el puente va justo detras del frame en la cola (no en modo cola, donde la
  // capa no espera al juego).
  const uint32_t image = info->pImageIndices[0];
  const bool queue_mode = timing && g_queue_mode && g_interval > 1;
  const VkSemaphore bsem = queue_mode ? VK_NULL_HANDLE
      : bridge_submit(d, sc, queue, image, info->waitSemaphoreCount, info->pWaitSemaphores);
  VkPresentInfoKHR base_info = *info;
  if (bsem) {
    base_info.waitSemaphoreCount = 1;
    base_info.pWaitSemaphores = &bsem;
  }
  // Entregar el frame a gamescope: no antes de "planned" ni de la regla de la linea App, y
  // con la GPU ya terminada.
  auto hand_off = [&](int64_t planned, const void* chain) -> VkResult {
    int64_t t = planned > arrival ? planned : arrival;
    const int64_t fl = app_floor(sc);
    if (t < fl) t = fl;
    g_sleep_until(t);
    if (bsem) bridge_wait(d, sc, image);
    app_mark(sc, t);
    VkPresentInfoKHR copy = base_info;
    copy.pNext = chain;
    return d->QueuePresentKHR(queue, &copy);
  };

  // N=1 (meta = Hz: 90 a 90 Hz, 60 a 60 Hz...). Gamescope convierte la swapchain a
  // MAILBOX y no frena al juego: sin la capa, el juego fabrica frames de mas y el
  // compositor descarta los que caen en el mismo refresco (App < 11,11 ms). Hasta la
  // v1.5 la capa solo media a esta meta, asi que no limitaba.
  //
  // Ahora cada frame tiene su propio refresco: el siguiente al del frame anterior, o el
  // primero al que pueda llegar si el juego va tarde (sin recuperar). La capa retiene al
  // juego hasta "refresco - margen" y suelta el frame sin pedir hora (desiredPresentTime
  // = 0), asi que nunca empuja al refresco siguiente un frame que llegaba a tiempo.
  // El margen empieza en medio refresco y crece si gamescope informa de que un frame
  // salio despues de su refresco (GPU lenta).
  if (g_interval == 1) {
    if (!sc->lead) sc->lead = P / 2;
    int64_t now = g_now();
    int64_t base = now + sc->lead;
    if (base < sc->next_min) base = sc->next_min;
    int64_t target = base;
    const bool grid = timing && sc->anchor;
    if (grid) {
      int64_t k = (base - sc->anchor + P - 1) / P;  // primer refresco de la rejilla >= base
      target = sc->anchor + k * P;
    }
    // El siguiente, en el refresco de despues como pronto (con rejilla se redondea a ella).
    sc->next_min = grid ? target + P - P / 4 : target + P;
    if (!timing) return hand_off(target - sc->lead, info->pNext);
    uint32_t id = ++sc->present_id;
    sc->slot_target[id % 64] = target;
    VkPresentTimeGOOGLE t{id, 0};  // 0 = lo antes posible
    VkPresentTimesInfoGOOGLE times{VK_STRUCTURE_TYPE_PRESENT_TIMES_INFO_GOOGLE, info->pNext, 1, &t};
    return hand_off(target - sc->lead, &times);
  }

  // Refresco objetivo: no antes de next_min y no antes de "ahora + medio refresco"
  // (tiempo para que el frame llegue al compositor).
  int64_t now = g_now();
  int64_t base = now + P / 2 > sc->next_min ? now + P / 2 : sc->next_min;
  int64_t target = base;
  if (timing && sc->anchor) {
    int64_t k = (base - sc->anchor + P - 1) / P;  // primer refresco de la rejilla >= base
    target = sc->anchor + k * P;
  }

  if (queue_mode) {
    // Modo cola: el juego no espera aqui; puede ir hasta N frames por delante (los
    // que deje su latencia y la swapchain) y usar el tiempo completo de la meta.
    // Cada frame en cola sale N refrescos despues del anterior, contando desde el
    // ultimo que gamescope confirmo que se mostro.
    if (sc->seen_id) {
      int64_t floor = sc->seen_actual + int64_t(sc->present_id + 1 - sc->seen_id) * goal;
      if (floor > target) {
        int64_t k = sc->anchor ? (floor - sc->anchor + P - 1 - P / 4) / P : 0;
        target = sc->anchor ? sc->anchor + k * P : floor;
        if (target < floor - P / 4) target += P;
      }
    }
    VkPresentTimeGOOGLE t{++sc->present_id, uint64_t(target - P / 2)};
    VkPresentTimesInfoGOOGLE times{VK_STRUCTURE_TYPE_PRESENT_TIMES_INFO_GOOGLE, info->pNext, 1, &t};
    VkPresentInfoKHR copy = *info;
    copy.pNext = &times;
    sc->next_min = target + goal - P / 4;
    return d->QueuePresentKHR(queue, &copy);
  }

  if (timing) {
    // Frenar al juego hasta ~1 refresco antes; el compositor hace el resto exacto.
    g_sleep_until(target - P);

    // Contar desde cuando se mostro DE VERDAD el frame anterior, no desde cuando se pidio:
    // si la GPU lo termino tarde y salio un refresco despues, este tambien se retrasa.
    // (Con N=1 basta el FIFO del compositor: un frame por refresco.)
    if (g_interval > 1 && sc->present_id) {
      const int64_t give_up = target - P / 2;
      while (sc->seen_id < sc->present_id && g_now() < give_up) {
        g_sleep_until(g_now() + 500'000);
        read_feedback(sc);
      }
      int64_t floor;
      if (sc->seen_id >= sc->present_id) {
        floor = sc->seen_actual + goal;             // el anterior ya salio: N refrescos despues
      } else {
        // el anterior aun no se ha mostrado: saldra como pronto en el proximo refresco
        int64_t now2 = g_now();
        int64_t next_vb = sc->anchor ? sc->anchor + ((now2 - sc->anchor + P - 1) / P) * P : now2 + P;
        floor = next_vb + goal;
      }
      if (floor > target) {
        int64_t k = sc->anchor ? (floor - sc->anchor + P - 1 - P / 4) / P : 0;
        target = sc->anchor ? sc->anchor + k * P : floor;
        if (target < floor - P / 4) target += P;
        g_sleep_until(target - P);
      }
    }
    VkPresentTimeGOOGLE t{++sc->present_id, uint64_t(target - P / 2)};  // redondea a "target"
    VkPresentTimesInfoGOOGLE times{VK_STRUCTURE_TYPE_PRESENT_TIMES_INFO_GOOGLE, info->pNext, 1, &t};
    sc->next_min = target + goal - P / 4;  // el siguiente, N refrescos despues como minimo
    return hand_off(target - P, &times);
  }

  // Modo temporizador: soltar el frame en "target" y contar desde ahi. Si el juego
  // llega tarde, base = ahora y el siguiente sale N refrescos despues: sin recuperar.
  sc->next_min = target + goal;
  return hand_off(target, info->pNext);
}


// ------------------------------------------------- hilo de presentacion
//
// FLATLINE_THREAD=1. El juego entrega el frame (vkQueuePresentKHR) y sigue trabajando;
// un hilo de la capa lo suelta a gamescope siempre con el mismo margen antes de su
// refresco. Asi la CPU y la GPU del juego trabajan en paralelo (como en el modo cola) y,
// ademas, los frames le llegan a gamescope a ritmo fijo: la linea App queda plana.
// Como mucho hay un frame en espera: si el juego trae otro, espera a que salga el anterior.

// Primer refresco de la rejilla >= t (o t si aun no hay rejilla).
int64_t snap_up(const Swapchain* sc, int64_t t, bool grid) {
  if (!grid) return t;
  const int64_t P = sc->period;
  return sc->anchor + ((t - sc->anchor + P - 1) / P) * P;
}

// Elige el refresco del frame que llego en "arrival" y a que hora soltarlo.
// Devuelve desiredPresentTime (0 = lo antes posible).
uint64_t thread_schedule(Swapchain* sc, int64_t arrival, int64_t* release, int64_t* target_out) {
  DeviceData* d = sc->dev;
  const int64_t P = sc->period;
  const int64_t goal = P * g_interval;
  if (d->timing) {
    std::lock_guard<std::mutex> l(sc->sclock);
    read_feedback(sc);
  }
  const bool grid = d->timing && sc->anchor;
  if (g_interval == 1) {
    // Igual que el modo normal a meta = Hz: refresco propio, sin pedir hora al compositor.
    if (!sc->lead) sc->lead = P / 2;
    int64_t base = arrival + sc->lead > sc->next_min ? arrival + sc->lead : sc->next_min;
    int64_t target = snap_up(sc, base, grid);
    sc->next_min = grid ? target + P - P / 4 : target + P;
    *release = target - sc->lead;
    *target_out = target;
    return 0;
  }
  int64_t base = arrival + P / 2 > sc->next_min ? arrival + P / 2 : sc->next_min;
  int64_t target = snap_up(sc, base, grid);
  // Contar desde cuando se mostro DE VERDAD el anterior (como el modo normal).
  if (d->timing && sc->present_id) {
    const int64_t give_up = target - P / 2;
    while (sc->seen_id < sc->present_id && g_now() < give_up) {
      g_sleep_until(g_now() + 500'000);
      std::lock_guard<std::mutex> l(sc->sclock);
      read_feedback(sc);
    }
    int64_t floor;
    if (sc->seen_id >= sc->present_id) {
      floor = sc->seen_actual + goal;
    } else {
      int64_t now2 = g_now();
      floor = (sc->anchor ? snap_up(sc, now2, true) : now2 + P) + goal;
    }
    if (floor > target) target = snap_up(sc, floor - P / 4, grid);
  }
  sc->next_min = target + goal - P / 4;
  *release = target - P / 2;
  *target_out = target;
  return d->timing ? uint64_t(target - P / 2) : 0;
}

void present_thread(Swapchain* sc) {
  DeviceData* d = sc->dev;
  std::unique_lock<std::mutex> lk(sc->m);
  for (;;) {
    sc->cv.wait(lk, [&] { return sc->has_pending || sc->stop; });
    if (!sc->has_pending) break;  // stop sin nada pendiente
    const int64_t arrival = sc->p_arrival;
    lk.unlock();

    int64_t release = 0, target = 0;
    uint64_t desired = thread_schedule(sc, arrival, &release, &target);
    if (release < arrival) release = arrival;
    const int64_t fl = app_floor(sc);  // linea App: nunca menos que la meta
    if (release < fl) release = fl;

    // Esperar a la hora de soltarlo, tambien al vaciar (WaitIdle) o al destruir: como mucho es
    // un frame, y soltarlo antes lo meteria en el refresco del anterior y gamescope
    // descartaria uno.
    lk.lock();
    for (;;) {
      int64_t left = release - g_now();
      if (left <= g_spin_ns) break;
      sc->cv.wait_for(lk, std::chrono::nanoseconds(left - g_spin_ns));
    }
    lk.unlock();
    g_sleep_until(release);  // ultimo tramo exacto
    if (sc->p_bsem) bridge_wait(d, sc, sc->p_image);  // frame terminado en la GPU

    // Soltar el frame.
    lk.lock();
    VkPresentTimeGOOGLE t{++sc->present_id, desired};
    sc->slot_target[t.presentID % 64] = target;
    VkPresentTimesInfoGOOGLE times{VK_STRUCTURE_TYPE_PRESENT_TIMES_INFO_GOOGLE, nullptr, 1, &t};
    VkPresentIdKHR pid{VK_STRUCTURE_TYPE_PRESENT_ID_KHR, nullptr, 1, &sc->p_id};
    const void* chain = nullptr;
    if (d->timing) chain = &times;
    if (sc->p_has_id) {
      pid.pNext = chain;
      chain = &pid;
    }
    VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, chain, uint32_t(sc->p_waits.size()),
                        sc->p_waits.data(), 1, &sc->handle, &sc->p_image, nullptr};
    VkQueue q = sc->p_queue;
    VkResult r;
    {
      std::lock_guard<std::mutex> sl(sc->sclock);
      std::lock_guard<std::mutex> ql(d->qlock);
      app_mark(sc, release);  // la hora de la entrega, justo antes de darselo al driver
      r = d->QueuePresentKHR(q, &pi);
    }
    if (r != VK_SUCCESS) sc->deferred = r;
    sc->has_pending = false;
    sc->cv.notify_all();
    if (g_live) {
      // Lectura en vivo: escribir ahora, con el frame ya entregado y sin el candado.
      lk.unlock();
      live_flush(sc);
      lk.lock();
    }
  }
}

// Espera a que se entregue el frame en espera (antes de WaitIdle, de recrear o destruir la
// swapchain). Como mucho, un frame.
void flush_pending(Swapchain* sc) {
  std::unique_lock<std::mutex> lk(sc->m);
  sc->cv.wait(lk, [&] { return !sc->has_pending; });
}

void stop_thread(Swapchain* sc) {
  if (!sc->th.joinable()) return;
  {
    std::lock_guard<std::mutex> lk(sc->m);
    sc->stop = true;
    sc->cv.notify_all();
  }
  sc->th.join();
}

void flush_device(DeviceData* d) {
  for (Swapchain* sc : swapchains_of(d)) flush_pending(sc);
}

// El juego entrega un frame al hilo. Devuelve lo que el hilo obtuvo en el present anterior.
VkResult enqueue_present(Swapchain* sc, VkQueue queue, const VkPresentInfoKHR* info, const VkPresentIdKHR* id) {
  std::unique_lock<std::mutex> lk(sc->m);
  sc->cv.wait(lk, [&] { return !sc->has_pending || sc->stop; });
  DeviceData* d = sc->dev;
  // Puente de GPU justo detras del frame (la cola es del juego: con su candado).
  VkSemaphore bsem;
  {
    std::lock_guard<std::mutex> ql(d->qlock);
    bsem = bridge_submit(d, sc, queue, info->pImageIndices[0], info->waitSemaphoreCount, info->pWaitSemaphores);
  }
  VkResult r = sc->deferred;
  sc->deferred = VK_SUCCESS;
  sc->p_queue = queue;
  sc->p_image = info->pImageIndices[0];
  sc->p_bsem = bsem;
  if (bsem) sc->p_waits.assign(1, bsem);
  else sc->p_waits.assign(info->pWaitSemaphores, info->pWaitSemaphores + info->waitSemaphoreCount);
  sc->p_has_id = id && id->pPresentIds;
  sc->p_id = sc->p_has_id ? id->pPresentIds[0] : 0;
  sc->p_arrival = g_now();
  sc->has_pending = true;
  sc->cv.notify_all();
  if (info->pResults) info->pResults[0] = r;
  return r;
}

VKAPI_ATTR VkResult VKAPI_CALL layer_QueuePresentKHR(VkQueue queue, const VkPresentInfoKHR* info) {
  if (!g_thread) {
    VkResult r = present_paced(queue, info);
    if (g_live && info->swapchainCount == 1) live_flush(swapchain_of(info->pSwapchains[0]));
    return r;
  }
  DeviceData* d = device_of(dkey(queue));
  Swapchain* sc = info->swapchainCount == 1 ? swapchain_of(info->pSwapchains[0]) : nullptr;
  // Solo se difieren presents sencillos: una swapchain y, como mucho, VkPresentIdKHR.
  const VkPresentIdKHR* id = nullptr;
  bool simple = sc && sc->th.joinable();
  for (auto* s = static_cast<const VkBaseInStructure*>(info->pNext); simple && s; s = s->pNext) {
    if (s->sType == VK_STRUCTURE_TYPE_PRESENT_ID_KHR) id = reinterpret_cast<const VkPresentIdKHR*>(s);
    else simple = false;
  }
  if (simple) {
    if (!sc->logged_mode) {
      LOG("ritmo: hilo de presentacion, %s",
          d->timing ? "rejilla de pantalla (display timing)" : "temporizador");
      sc->logged_mode = true;
    }
    return enqueue_present(sc, queue, info, id);
  }
  // Present que no sabemos diferir: el de siempre, con las colas y la swapchain bloqueadas.
  if (sc) flush_pending(sc);
  VkResult r;
  {
    std::unique_lock<std::mutex> sl;
    if (sc) sl = std::unique_lock<std::mutex>(sc->sclock);
    std::lock_guard<std::mutex> ql(d->qlock);
    r = present_paced(queue, info);
  }
  if (g_live && sc) live_flush(sc);
  return r;
}

// --- funciones de cola y de swapchain, solo con el hilo de presentacion

VKAPI_ATTR VkResult VKAPI_CALL layer_QueueSubmit(VkQueue q, uint32_t n, const VkSubmitInfo* s, VkFence f) {
  DeviceData* d = device_of(dkey(q));
  std::lock_guard<std::mutex> l(d->qlock);
  return d->QueueSubmit(q, n, s, f);
}

VKAPI_ATTR VkResult VKAPI_CALL layer_QueueSubmit2(VkQueue q, uint32_t n, const VkSubmitInfo2* s, VkFence f) {
  DeviceData* d = device_of(dkey(q));
  std::lock_guard<std::mutex> l(d->qlock);
  return d->QueueSubmit2(q, n, s, f);
}

VKAPI_ATTR VkResult VKAPI_CALL layer_QueueSubmit2KHR(VkQueue q, uint32_t n, const VkSubmitInfo2* s, VkFence f) {
  DeviceData* d = device_of(dkey(q));
  std::lock_guard<std::mutex> l(d->qlock);
  return d->QueueSubmit2KHR(q, n, s, f);
}

VKAPI_ATTR VkResult VKAPI_CALL layer_QueueBindSparse(VkQueue q, uint32_t n, const VkBindSparseInfo* b, VkFence f) {
  DeviceData* d = device_of(dkey(q));
  std::lock_guard<std::mutex> l(d->qlock);
  return d->QueueBindSparse(q, n, b, f);
}

VKAPI_ATTR VkResult VKAPI_CALL layer_QueueWaitIdle(VkQueue q) {
  DeviceData* d = device_of(dkey(q));
  flush_device(d);  // el juego espera que todo lo que "presento" ya este en la cola
  std::lock_guard<std::mutex> l(d->qlock);
  return d->QueueWaitIdle(q);
}

VKAPI_ATTR VkResult VKAPI_CALL layer_DeviceWaitIdle(VkDevice device) {
  DeviceData* d = device_of(dkey(device));
  flush_device(d);
  std::lock_guard<std::mutex> l(d->qlock);
  return d->DeviceWaitIdle(device);
}

// vkAcquireNextImage y el present de una swapchain no pueden ir a la vez. Nunca se espera
// una imagen con el candado tomado (el hilo podria necesitarlo para liberar una): se
// intenta sin esperar y, si no hay imagen, se suelta el candado y se reintenta.
template <typename F>
VkResult acquire_polling(Swapchain* sc, uint64_t timeout, F try_acquire) {
  const uint64_t cap = uint64_t(INT64_MAX / 4);
  const int64_t deadline = timeout == UINT64_MAX ? INT64_MAX : g_now() + int64_t(timeout < cap ? timeout : cap);
  for (;;) {
    VkResult r;
    {
      std::lock_guard<std::mutex> l(sc->sclock);
      r = try_acquire();
    }
    if (r != VK_NOT_READY && r != VK_TIMEOUT) return r;
    if (g_now() >= deadline) return timeout ? VK_TIMEOUT : VK_NOT_READY;
    std::this_thread::sleep_for(std::chrono::microseconds(200));
  }
}

VKAPI_ATTR VkResult VKAPI_CALL layer_AcquireNextImageKHR(VkDevice device, VkSwapchainKHR swapchain,
                                                         uint64_t timeout, VkSemaphore sem, VkFence fence,
                                                         uint32_t* index) {
  DeviceData* d = device_of(dkey(device));
  Swapchain* sc = swapchain_of(swapchain);
  if (!sc) return d->AcquireNextImageKHR(device, swapchain, timeout, sem, fence, index);
  return acquire_polling(sc, timeout, [&] {
    return d->AcquireNextImageKHR(device, swapchain, 0, sem, fence, index);
  });
}

VKAPI_ATTR VkResult VKAPI_CALL layer_AcquireNextImage2KHR(VkDevice device, const VkAcquireNextImageInfoKHR* info,
                                                          uint32_t* index) {
  DeviceData* d = device_of(dkey(device));
  Swapchain* sc = swapchain_of(info->swapchain);
  if (!sc) return d->AcquireNextImage2KHR(device, info, index);
  VkAcquireNextImageInfoKHR ai = *info;
  ai.timeout = 0;
  return acquire_polling(sc, info->timeout, [&] { return d->AcquireNextImage2KHR(device, &ai, index); });
}

// Devuelve el gancho del hilo de presentacion para "name", o nullptr.
PFN_vkVoidFunction thread_hook(DeviceData* d, const char* name) {
  if (!g_thread || !d) return nullptr;
#define TH(fn) \
  if (!strcmp(name, "vk" #fn)) return d->fn ? (PFN_vkVoidFunction)&layer_##fn : nullptr
  TH(QueueSubmit);
  TH(QueueSubmit2);
  TH(QueueSubmit2KHR);
  TH(QueueBindSparse);
  TH(QueueWaitIdle);
  TH(DeviceWaitIdle);
  TH(AcquireNextImageKHR);
  TH(AcquireNextImage2KHR);
#undef TH
  return nullptr;
}

// ---------------------------------------------------------- proc addr

PFN_vkVoidFunction device_hook(const char* name);

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL layer_GetDeviceProcAddr(VkDevice device, const char* name) {
  if (PFN_vkVoidFunction f = device_hook(name)) return f;
  DeviceData* d = device_of(dkey(device));
  if (PFN_vkVoidFunction f = thread_hook(d, name)) return f;
  return d ? d->gdpa(device, name) : nullptr;
}

PFN_vkVoidFunction device_hook(const char* name) {
#define HOOK(fn) \
  if (!strcmp(name, "vk" #fn)) return (PFN_vkVoidFunction)&layer_##fn
  HOOK(GetDeviceProcAddr);
  HOOK(DestroyDevice);
  HOOK(CreateSwapchainKHR);
  HOOK(DestroySwapchainKHR);
  HOOK(QueuePresentKHR);
#undef HOOK
  return nullptr;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL layer_GetInstanceProcAddr(VkInstance instance,
                                                                   const char* name) {
#define HOOK(fn) \
  if (!strcmp(name, "vk" #fn)) return (PFN_vkVoidFunction)&layer_##fn
  HOOK(GetInstanceProcAddr);
  HOOK(CreateInstance);
  HOOK(DestroyInstance);
  HOOK(CreateDevice);
#undef HOOK
  if (PFN_vkVoidFunction f = device_hook(name)) return f;
  if (!instance) return nullptr;
  InstanceData* d = instance_of(dkey(instance));
  return d ? d->gipa(instance, name) : nullptr;
}

}  // namespace

FL_EXPORT VKAPI_ATTR VkResult VKAPI_CALL
vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface* v) {
  load_config();
  if (v->loaderLayerInterfaceVersion > 2) v->loaderLayerInterfaceVersion = 2;
  v->pfnGetInstanceProcAddr = layer_GetInstanceProcAddr;
  v->pfnGetDeviceProcAddr = layer_GetDeviceProcAddr;
  v->pfnGetPhysicalDeviceProcAddr = nullptr;
  return VK_SUCCESS;
}
