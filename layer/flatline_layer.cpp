// FlatlineonDeck - capa Vulkan de ritmo de frames (v2).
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
//   FLATLINE_DEBUG=1          mensajes [flatline] en stderr
//   DISABLE_FLATLINE_LAYER=1  la desactiva aunque este instalada

#include <vulkan/vk_layer.h>
#include <vulkan/vulkan.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#define FL_EXPORT extern "C" __attribute__((visibility("default")))

namespace {

constexpr const char* kTimingExt = VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME;
constexpr int64_t kSpinNs = 500'000;            // ultimos 0,5 ms en espera activa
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
    if (left > kSpinNs) {
      int64_t s = left - kSpinNs;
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
bool g_debug = false;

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
  if (const char* v = getenv("FLATLINE_DEBUG")) g_debug = v[0] == '1';
  if (g_debug)
    fprintf(stderr, "[flatline] capa v2 cargada: %u refrescos por frame\n", g_interval);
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
  static_assert(sizeof(T) == sizeof(uint64_t), "solo 64 bits");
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
  // estadisticas de frames mostrados (con display timing)
  int64_t last_actual = 0;
  uint32_t n = 0, below = 0, late = 0;
  int64_t min_iv = INT64_MAX, max_iv = 0;
  bool logged_mode = false;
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
  if (timing) {
    LOAD(GetRefreshCycleDurationGOOGLE);
    LOAD(GetPastPresentationTimingGOOGLE);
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
  VkResult res = d->CreateSwapchainKHR(device, &ci, alloc, out);
  if (res != VK_SUCCESS) res = d->CreateSwapchainKHR(device, info, alloc, out);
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
  LOG("swapchain %ux%u, refresco %.3f ms, meta %.3f ms", ci.imageExtent.width, ci.imageExtent.height,
      sc->period / 1e6, sc->period * g_interval / 1e6);
  std::lock_guard<std::mutex> l(g_lock);
  g_swapchains[h64(*out)] = sc;
  return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL layer_DestroySwapchainKHR(VkDevice device, VkSwapchainKHR swapchain,
                                                     const VkAllocationCallbacks* alloc) {
  DeviceData* d = device_of(dkey(device));
  if (Swapchain* sc = swapchain_of(swapchain)) {
    std::lock_guard<std::mutex> l(g_lock);
    g_swapchains.erase(h64(swapchain));
    delete sc;
  }
  d->DestroySwapchainKHR(device, swapchain, alloc);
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
    if (past[i].presentID >= sc->seen_id) {
      sc->seen_id = past[i].presentID;
      sc->seen_actual = actual;
    }
    // desiredPresentTime = refresco pedido - P/2: salio tarde si paso de ese refresco
    if (past[i].desiredPresentTime && actual > int64_t(past[i].desiredPresentTime) + sc->period)
      sc->late++;
    if (sc->last_actual && actual > sc->last_actual) {
      int64_t iv = actual - sc->last_actual;
      if (iv < sc->min_iv) sc->min_iv = iv;
      if (iv > sc->max_iv) sc->max_iv = iv;
      if (iv < goal - sc->period / 2) sc->below++;
      sc->n++;
    }
    sc->last_actual = actual;
  }
  if (g_debug && sc->n >= kStatsEvery) {
    LOG("pantalla: %u frames, minimo %.2f ms, maximo %.2f ms, por debajo de la meta: %u, "
        "llegaron tarde (GPU/CPU): %u", sc->n, sc->min_iv / 1e6, sc->max_iv / 1e6, sc->below, sc->late);
    sc->n = sc->below = sc->late = 0;
    sc->min_iv = INT64_MAX;
    sc->max_iv = 0;
  }
}

VKAPI_ATTR VkResult VKAPI_CALL layer_QueuePresentKHR(VkQueue queue, const VkPresentInfoKHR* info) {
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

  // N=1 (p. ej. 90 FPS a 90 Hz): el minimo de 1 refresco por frame ya lo garantiza el
  // compositor (no muestra dos frames en el mismo refresco). Retener aqui solo anadiria
  // retraso: el margen de abajo empujaba frames que llegaban a tiempo al refresco
  // siguiente y el juego caia a ritmo de 45 a ratos. Solo se mide.
  if (g_interval == 1) {
    if (!timing) return d->QueuePresentKHR(queue, info);
    VkPresentTimeGOOGLE t{++sc->present_id, 0};  // 0 = lo antes posible
    VkPresentTimesInfoGOOGLE times{VK_STRUCTURE_TYPE_PRESENT_TIMES_INFO_GOOGLE, info->pNext, 1, &t};
    VkPresentInfoKHR copy = *info;
    copy.pNext = &times;
    return d->QueuePresentKHR(queue, &copy);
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

  if (timing && g_queue_mode) {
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
    VkPresentInfoKHR copy = *info;
    copy.pNext = &times;
    sc->next_min = target + goal - P / 4;  // el siguiente, N refrescos despues como minimo
    return d->QueuePresentKHR(queue, &copy);
  }

  // Modo temporizador: soltar el frame en "target" y contar desde ahi. Si el juego
  // llega tarde, base = ahora y el siguiente sale N refrescos despues: sin recuperar.
  g_sleep_until(target);
  sc->next_min = target + goal;
  return d->QueuePresentKHR(queue, info);
}

// ---------------------------------------------------------- proc addr

PFN_vkVoidFunction device_hook(const char* name);

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL layer_GetDeviceProcAddr(VkDevice device, const char* name) {
  if (PFN_vkVoidFunction f = device_hook(name)) return f;
  DeviceData* d = device_of(dkey(device));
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
