#include <android/looper.h>
#include <android/sensor.h>

#include <fcntl.h>
#include <pthread.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "armbat/a32_machine.h"
#include "armbat/guest_arena.h"
#include "armbat/hle.h"
#include "armbat/log.h"

// The platform sensor API (android/sensor.h).
//
// Motion input is reached through this family and nothing else: libunity imports
// ASensorManager_getInstance and drops its tilt controls when the call answers
// null, which is what left a tilt-driven game without them. The device has the
// sensors, so every call is forwarded to the real libandroid implementation and
// the container keeps only the bookkeeping the address spaces force on it.
//
// An ASensor* the archive holds is a four-byte cell in the HLE data area whose
// value is an index into the table below, and an ASensorEventQueue* is a handle
// for one of the records below. The archive never dereferences either, so the
// numbering is the container's.
//
// A host ASensorEventQueue belongs to a host ALooper and is not a descriptor, so
// it cannot be attached to the guest's emulated looper. Each guest queue owns a
// host queue and a thread that polls it; the thread moves the samples into the
// guest-side record and raises the wake descriptor, which the guest looper does
// poll. Nothing is merged across queues: two archives asking for the same sensor
// at different periods get exactly what each of them asked for.

namespace armbat {
namespace {

HleRegistry* g_registry = nullptr;

// The idents the queue thread gives its own looper sources.
constexpr int kSensorIdent = 1;
constexpr int kCommandIdent = 2;

// The report rate used until the archive asks for one. A tilt control reads at
// 50 Hz; asking the sensor for its own minimum would sample for nothing.
constexpr std::int32_t kDefaultRateUs = 20000;

// A queue nobody drains is not being used; a second of the newest samples is
// enough to catch up when it resumes, and it must not grow without bound while
// the archive is paused.
constexpr std::size_t kQueueCapacity = 256;

// Long enough that an idle game does not wake for anything, short enough that a
// stopped queue thread is noticed even when its pipes are gone.
constexpr int kPollTimeoutMs = 500;

struct Sensor {
    ASensor const* host = nullptr;
    std::int32_t type = 0;
    // The name the platform gives this sensor in an ASensorEvent, and the same
    // number ASensor_getHandle answers. An event is mapped back to its sensor by
    // that number, so the two answers have to agree.
    std::int32_t handle = 0;
    std::uint32_t token = 0;
    std::uint32_t name = 0;
    std::uint32_t vendor = 0;
};

enum class CommandKind { Enable, Disable, Rate };

// One change of a host queue's state. Only that queue's thread touches its host
// queue, so enabling a sensor from the archive's thread is a command it picks
// up on its next wake instead of a second writer.
struct Command {
    CommandKind kind = CommandKind::Enable;
    std::uint32_t index = 0;
    std::int32_t rate = kDefaultRateUs;
};

// One queue the archive created, together with the host queue it maps to. The
// thread below fills the samples, the archive drains them from its own thread,
// so everything behind the descriptors is guarded.
struct SensorQueue {
    std::uint32_t looper = 0;
    std::uint32_t ident = 0;
    std::uint32_t callback = 0;
    std::uint32_t data = 0;
    // Polled by the guest looper while samples wait.
    int wake_read = -1;
    int wake_write = -1;
    // Wakes this queue's thread to apply a command.
    int command_read = -1;
    int command_write = -1;

    // Table indices this queue enabled and the period it asked for each. The
    // host queue belongs to this record alone, so the period is passed through
    // instead of being folded with what other queues want.
    std::vector<std::uint32_t> enabled;
    std::unordered_map<std::uint32_t, std::int32_t> rates;

    std::deque<ASensorEvent> events;
    std::mutex mutex;

    std::mutex command_mutex;
    std::deque<Command> commands;

    std::thread thread;
    std::atomic<bool> stop{false};
    // Serializes teardown: the archive can destroy the queue while the container
    // is shutting the guest down, and two joiners on one thread object abort.
    std::mutex stop_mutex;
};

struct SensorState {
    std::mutex mutex;  // manager, sensors, list_address, queues
    ASensorManager* manager = nullptr;
    std::vector<Sensor> sensors;
    std::uint32_t list_address = 0;
    std::unordered_map<std::uint32_t, std::shared_ptr<SensorQueue>> queues;
    std::uint32_t next_handle = 1;
};

SensorState& State() {
    // Deliberately leaked: a queue thread and a queue destroyed last both reach
    // it, and neither is ordered against the static destructors.
    static SensorState* state = new SensorState();
    return *state;
}

void SetNonBlocking(int fd) {
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags >= 0) {
        ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
}

int CreatePipe(int* read_fd, int* write_fd) {
    int fds[2] = {-1, -1};
    if (::pipe(fds) != 0) {
        return -1;
    }
    SetNonBlocking(fds[0]);
    SetNonBlocking(fds[1]);
    *read_fd = fds[0];
    *write_fd = fds[1];
    return 0;
}

void ClosePipe(int* read_fd, int* write_fd) {
    if (*read_fd >= 0) {
        ::close(*read_fd);
        *read_fd = -1;
    }
    if (*write_fd >= 0) {
        ::close(*write_fd);
        *write_fd = -1;
    }
}

std::uint32_t CopyString(HleRegistry& registry, const char* text) {
    if (text == nullptr) {
        text = "";
    }
    const std::size_t length = std::strlen(text);
    const std::uint32_t size = static_cast<std::uint32_t>(length + 1);
    const std::uint32_t address = registry.AllocateData(size);
    if (address == 0) {
        return 0;
    }
    std::memcpy(registry.Arena().Ptr(address), text, length + 1);
    return address;
}

void Post(const std::shared_ptr<SensorQueue>& queue, Command command) {
    const std::lock_guard lock(queue->command_mutex);
    queue->commands.push_back(command);
    if (queue->command_write >= 0) {
        // A full pipe already carries a wake the thread has not taken yet.
        const char byte = 1;
        const ssize_t written = ::write(queue->command_write, &byte, 1);
        (void)written;
    }
}

// The descriptor is a level that mirrors the queue: readable while events wait,
// quiet once they are gone. The archive drains the events through getEvents and
// never touches the descriptor, so the wake bytes have to leave with them --
// otherwise a callback source stays readable forever, ALooper_pollAll keeps
// dispatching it, and the frame loop never returns. getEvents holds the queue
// mutex while it drains, which is what keeps the pump from raising the level in
// the middle of it.
void ClearWake(SensorQueue* queue) {
    if (queue->wake_read < 0) {
        return;
    }
    char buffer[64];
    while (::read(queue->wake_read, buffer, sizeof(buffer)) > 0) {
    }
}

void RaiseWake(SensorQueue* queue) {
    if (queue->wake_write < 0) {
        return;
    }
    const char byte = 1;
    const ssize_t written = ::write(queue->wake_write, &byte, 1);
    (void)written;
}

// Takes what the host queue accumulated and hands it to the guest record. The
// sample is copied unchanged: it is what the platform gives a native archive,
// reported in the device's own frame, and the archive turns it into screen axes
// from the rotation its display answers (see GuestDisplay on the Java side).
void DrainEvents(const std::shared_ptr<SensorQueue>& queue, ASensorEventQueue* host) {
    ASensorEvent batch[16];
    ssize_t count = 0;
    while ((count = ASensorEventQueue_getEvents(host, batch, 16)) > 0) {
        const std::lock_guard lock(queue->mutex);
        for (ssize_t i = 0; i < count; ++i) {
            const bool was_empty = queue->events.empty();
            if (queue->events.size() >= kQueueCapacity) {
                queue->events.pop_front();
            }
            queue->events.push_back(batch[i]);
            // One byte marks the empty to non-empty edge; a byte per sample
            // would leave the descriptor readable with nothing behind it and
            // the archive's looper would spin on it.
            if (was_empty) {
                RaiseWake(queue.get());
            }
        }
    }
}

void ApplyCommand(const std::shared_ptr<SensorQueue>& queue, ASensorEventQueue* host,
                  const Command& command) {
    SensorState& state = State();
    ASensor const* sensor = nullptr;
    std::int32_t type = 0;
    {
        const std::lock_guard lock(state.mutex);
        if (command.index >= state.sensors.size()) {
            return;
        }
        sensor = state.sensors[command.index].host;
        type = state.sensors[command.index].type;
    }
    switch (command.kind) {
        case CommandKind::Enable: {
            const int enabled = ASensorEventQueue_enableSensor(host, sensor);
            const int rated = ASensorEventQueue_setEventRate(host, sensor, command.rate);
            if (LogAllowed("sensor-host-enable", 8)) {
                ARMBAT_LOG_INFO("Armbat", "sensors: host enable type %d rate %d -> %d/%d", type,
                                command.rate, enabled, rated);
            }
            break;
        }
        case CommandKind::Disable:
            ASensorEventQueue_disableSensor(host, sensor);
            if (LogAllowed("sensor-host-disable", 8)) {
                ARMBAT_LOG_INFO("Armbat", "sensors: host disable type %d", type);
            }
            break;
        case CommandKind::Rate:
            ASensorEventQueue_setEventRate(host, sensor, command.rate);
            break;
    }
}

void DrainCommands(const std::shared_ptr<SensorQueue>& queue, ASensorEventQueue* host) {
    if (queue->command_read >= 0) {
        char buffer[64];
        while (::read(queue->command_read, buffer, sizeof(buffer)) > 0) {
        }
    }
    std::deque<Command> commands;
    {
        const std::lock_guard lock(queue->command_mutex);
        commands.swap(queue->commands);
    }
    for (const Command& command : commands) {
        ApplyCommand(queue, host, command);
    }
}

void QueueThread(std::shared_ptr<SensorQueue> queue, ASensorManager* manager) {
    pthread_setname_np(pthread_self(), "armbat-sensors");
    ALooper* looper = ALooper_prepare(ALOOPER_PREPARE_ALLOW_NON_CALLBACKS);
    if (looper == nullptr) {
        ARMBAT_LOG_WARN("Armbat", "sensors: the queue has no looper");
        return;
    }
    ASensorEventQueue* host =
        ASensorManager_createEventQueue(manager, looper, kSensorIdent, nullptr, nullptr);
    if (host == nullptr) {
        ARMBAT_LOG_WARN("Armbat", "sensors: the host refused an event queue");
        return;
    }
    if (queue->command_read >= 0) {
        const int added = ALooper_addFd(looper, queue->command_read, kCommandIdent,
                                       ALOOPER_EVENT_INPUT, nullptr, nullptr);
        if (LogAllowed("sensor-pump", 2)) {
            ARMBAT_LOG_INFO("Armbat", "sensors: queue up, command fd %d addFd=%d",
                            queue->command_read, added);
        }
    }
    for (;;) {
        const int ident = ALooper_pollOnce(kPollTimeoutMs, nullptr, nullptr, nullptr);
        if (queue->stop.load(std::memory_order_acquire)) {
            break;
        }
        if (ident == kCommandIdent) {
            DrainCommands(queue, host);
        } else if (ident == kSensorIdent) {
            DrainEvents(queue, host);
        } else if (ident >= 0) {
            if (LogAllowed("sensor-ident", 8)) {
                ARMBAT_LOG_INFO("Armbat", "sensors: unexpected looper ident %d", ident);
            }
        }
    }
    // Whatever the archive left enabled is disabled with the queue, so the
    // sensor stops costing power when the guest is gone.
    ASensorManager_destroyEventQueue(manager, host);
}

// Stops the thread and releases everything the record owns. The host queue dies
// on the thread that created it, so the join has to happen before the
// descriptors go away.
void StopQueue(const std::shared_ptr<SensorQueue>& queue) {
    const std::lock_guard stop_lock(queue->stop_mutex);
    queue->stop.store(true, std::memory_order_release);
    {
        const std::lock_guard lock(queue->command_mutex);
        if (queue->command_write >= 0) {
            const char byte = 1;
            const ssize_t written = ::write(queue->command_write, &byte, 1);
            (void)written;
        }
    }
    if (queue->thread.joinable()) {
        if (queue->thread.get_id() == std::this_thread::get_id()) {
            // The queue thread itself is asking; it leaves with the process.
            queue->thread.detach();
            return;
        }
        queue->thread.join();
    }
    if (queue->wake_read >= 0) {
        DetachGuestLooperSource(static_cast<std::uint32_t>(queue->wake_read));
    }
    {
        // Closing under the locks the writers take keeps a caller that already
        // found the queue from writing into a descriptor number the process has
        // since reused.
        const std::lock_guard lock(queue->mutex);
        ClosePipe(&queue->wake_read, &queue->wake_write);
        queue->events.clear();
    }
    {
        const std::lock_guard lock(queue->command_mutex);
        ClosePipe(&queue->command_read, &queue->command_write);
        queue->commands.clear();
    }
}

std::shared_ptr<SensorQueue> FindQueue(std::uint32_t handle) {
    SensorState& state = State();
    const std::lock_guard lock(state.mutex);
    const auto it = state.queues.find(handle);
    return it == state.queues.end() ? nullptr : it->second;
}

// The table index behind an ASensor* the archive passed, or -1 when the handle
// was never handed out (a freed sensor, or a pointer that is not ours).
int SensorIndex(HleCall& call, std::uint32_t address) {
    SensorState& state = State();
    std::uint32_t index = 0;
    if (!call.CopyIn(address, &index, sizeof(index))) {
        return -1;
    }
    const std::lock_guard lock(state.mutex);
    if (index >= state.sensors.size()) {
        return -1;
    }
    return static_cast<int>(index);
}

std::uint32_t DefaultSensor(std::uint32_t type) {
    SensorState& state = State();
    const std::lock_guard lock(state.mutex);
    for (const Sensor& sensor : state.sensors) {
        if (static_cast<std::uint32_t>(sensor.type) == type) {
            return sensor.token;
        }
    }
    return 0;
}

bool EnsureSensors() {
    if (g_registry == nullptr) {
        return false;
    }
    HleRegistry& registry = *g_registry;
    SensorState& state = State();
    const std::lock_guard lock(state.mutex);
    if (state.manager != nullptr) {
        return true;
    }

    // The manager belongs to this process, not to the guest: the guest's package
    // does not exist on the host, and the platform attributes sensor access to
    // the process making the call. getInstance() is the one form that asks for
    // the calling process's own attribution.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
    ASensorManager* manager = ASensorManager_getInstance();
#pragma GCC diagnostic pop
    if (manager == nullptr) {
        ARMBAT_LOG_WARN("Armbat", "sensors: no sensor manager on the host");
        return false;
    }
    ASensorList host_list = nullptr;
    const int host_count = ASensorManager_getSensorList(manager, &host_list);
    if (host_count <= 0 || host_list == nullptr) {
        ARMBAT_LOG_WARN("Armbat", "sensors: the host exposes none");
        return false;
    }
    for (int i = 0; i < host_count; ++i) {
        ASensor const* host = host_list[i];
        if (host == nullptr) {
            continue;
        }
        Sensor sensor;
        sensor.host = host;
        sensor.type = ASensor_getType(host);
        sensor.handle = ASensor_getHandle(host);
        sensor.token = registry.AllocateData(4);
        if (sensor.token == 0) {
            return false;
        }
        const std::uint32_t index = static_cast<std::uint32_t>(state.sensors.size());
        std::memcpy(registry.Arena().Ptr(sensor.token), &index, sizeof(index));
        sensor.name = CopyString(registry, ASensor_getName(host));
        sensor.vendor = CopyString(registry, ASensor_getVendor(host));
        state.sensors.push_back(sensor);
    }
    if (state.sensors.empty()) {
        return false;
    }
    const std::uint32_t bytes =
        static_cast<std::uint32_t>(state.sensors.size() * sizeof(std::uint32_t));
    state.list_address = registry.AllocateData(bytes);
    if (state.list_address == 0) {
        return false;
    }
    auto* cells = reinterpret_cast<std::uint32_t*>(registry.Arena().Ptr(state.list_address));
    for (std::size_t i = 0; i < state.sensors.size(); ++i) {
        cells[i] = state.sensors[i].token;
    }
    state.manager = manager;
    ARMBAT_LOG_INFO("Armbat", "sensors: %zu from the host", state.sensors.size());
    return true;
}

enum class SensorField { Name, Vendor, Type, Handle, MinDelay, Resolution, ReportingMode, WakeUp };

std::uint32_t SensorValue(HleCall& call, std::uint32_t address, SensorField field) {
    const int index = SensorIndex(call, address);
    if (index < 0) {
        // The platform answers -EINVAL for a handle that is not a sensor; the
        // other getters have no error answer and a zero is their "unknown".
        return field == SensorField::Handle ? static_cast<std::uint32_t>(-EINVAL) : 0u;
    }
    SensorState& state = State();
    const std::lock_guard lock(state.mutex);
    const Sensor& sensor = state.sensors[static_cast<std::size_t>(index)];
    switch (field) {
        case SensorField::Name:
            return sensor.name;
        case SensorField::Vendor:
            return sensor.vendor;
        case SensorField::Type:
            return static_cast<std::uint32_t>(sensor.type);
        case SensorField::Handle:
            return static_cast<std::uint32_t>(sensor.handle);
        case SensorField::MinDelay:
            return static_cast<std::uint32_t>(ASensor_getMinDelay(sensor.host));
        case SensorField::Resolution:
            return std::bit_cast<std::uint32_t>(ASensor_getResolution(sensor.host));
        case SensorField::ReportingMode:
            return static_cast<std::uint32_t>(ASensor_getReportingMode(sensor.host));
        case SensorField::WakeUp:
            return ASensor_isWakeUpSensor(sensor.host) ? 1u : 0u;
    }
    return 0;
}

}  // namespace

void RegisterSensorFunctions(HleRegistry& registry) {
    g_registry = &registry;

    // A null manager is how every sensor call answers "not on this device", so
    // the archive disables its motion input and keeps working.
    registry.Add("ASensorManager_getInstance", [](HleCall& call) {
        call.Return(EnsureSensors() ? 1u : 0u);
    });
    registry.Add("ASensorManager_getInstanceForPackage", [](HleCall& call) {
        call.Return(EnsureSensors() ? 1u : 0u);
    });
    registry.Add("ASensorManager_getSensorList", [](HleCall& call) {
        if (!EnsureSensors()) {
            call.Return(0);
            return;
        }
        SensorState& state = State();
        const std::lock_guard lock(state.mutex);
        // The list is a guest array of the handles, and its address is what the
        // caller's out-parameter receives.
        if (!call.CopyOut(call.Arg(1), &state.list_address, sizeof(state.list_address))) {
            call.Return(0);
            return;
        }
        call.Return(static_cast<std::uint32_t>(state.sensors.size()));
    });
    registry.Add("ASensorManager_getDefaultSensor", [](HleCall& call) {
        if (!EnsureSensors()) {
            call.Return(0);
            return;
        }
        const std::uint32_t token = DefaultSensor(call.Arg(1));
        if (LogAllowed("sensor-default", 16)) {
            ARMBAT_LOG_INFO("Armbat", "sensors: default for type %u -> 0x%08x", call.Arg(1),
                            token);
        }
        call.Return(token);
    });
    registry.Add("ASensorManager_getDefaultSensorByType", [](HleCall& call) {
        if (!EnsureSensors()) {
            call.Return(0);
            return;
        }
        call.Return(DefaultSensor(call.Arg(1)));
    });
    registry.Add("ASensorManager_getDefaultSensorEx", [](HleCall& call) {
        if (!EnsureSensors()) {
            call.Return(0);
            return;
        }
        call.Return(DefaultSensor(call.Arg(1)));
    });

    registry.Add("ASensorManager_createEventQueue", [](HleCall& call) {
        if (!EnsureSensors()) {
            call.Return(0);
            return;
        }
        ASensorManager* manager = nullptr;
        {
            SensorState& state = State();
            const std::lock_guard lock(state.mutex);
            manager = state.manager;
        }
        auto queue = std::make_shared<SensorQueue>();
        queue->looper = call.Arg(1);
        queue->ident = call.Arg(2);
        queue->callback = call.Arg(3);
        queue->data = call.Arg(4);
        if (CreatePipe(&queue->wake_read, &queue->wake_write) != 0) {
            call.Return(0);
            return;
        }
        if (CreatePipe(&queue->command_read, &queue->command_write) != 0) {
            ClosePipe(&queue->wake_read, &queue->wake_write);
            call.Return(0);
            return;
        }
        // The archive polls its own looper, so the queue has to be a source of
        // it: without this the samples arrive in a queue nobody is woken to read.
        AttachGuestLooperSource(queue->looper, static_cast<std::uint32_t>(queue->wake_read),
                                queue->ident, ALOOPER_EVENT_INPUT, queue->callback, queue->data);
        // The thread is running before the handle is visible, so a destroy that
        // races the create always finds something it can join.
        queue->thread = std::thread(QueueThread, queue, manager);
        std::uint32_t handle = 0;
        {
            SensorState& state = State();
            const std::lock_guard lock(state.mutex);
            handle = state.next_handle++;
            state.queues[handle] = queue;
        }
        ARMBAT_LOG_INFO("Armbat", "sensors: queue %u on looper %u ident %d cb=0x%08x data=0x%08x",
                        handle, queue->looper, static_cast<int>(queue->ident), queue->callback,
                        queue->data);
        call.Return(handle);
    });
    registry.Add("ASensorManager_destroyEventQueue", [](HleCall& call) {
        SensorState& state = State();
        std::shared_ptr<SensorQueue> queue;
        {
            const std::lock_guard lock(state.mutex);
            const auto it = state.queues.find(call.Arg(1));
            if (it == state.queues.end()) {
                // The platform answers an error for a queue it never handed out,
                // and the caller reads that answer from r0.
                call.Return(static_cast<std::uint32_t>(-EINVAL));
                return;
            }
            queue = it->second;
            state.queues.erase(it);
        }
        ARMBAT_LOG_INFO("Armbat", "sensors: destroy queue %u", call.Arg(1));
        // Disabling the sensors is the queue's own business: destroying the host
        // queue does it for every sensor still enabled on it.
        StopQueue(queue);
        call.Return(0);
    });

    registry.Add("ASensorEventQueue_enableSensor", [](HleCall& call) {
        const std::shared_ptr<SensorQueue> queue = FindQueue(call.Arg(0));
        const int index = SensorIndex(call, call.Arg(1));
        if (queue == nullptr || index < 0) {
            call.Return(static_cast<std::uint32_t>(-EINVAL));
            return;
        }
        const std::uint32_t slot = static_cast<std::uint32_t>(index);
        std::int32_t rate = kDefaultRateUs;
        {
            const std::lock_guard lock(queue->mutex);
            if (std::find(queue->enabled.begin(), queue->enabled.end(), slot) !=
                queue->enabled.end()) {
                // The platform keeps one reference per queue; a repeated enable
                // must not leave the sensor on after the queue is gone.
                call.Return(0);
                return;
            }
            queue->enabled.push_back(slot);
            const auto it = queue->rates.find(slot);
            rate = it == queue->rates.end() ? kDefaultRateUs : it->second;
            queue->rates[slot] = rate;
        }
        Post(queue, Command{CommandKind::Enable, slot, rate});
        if (LogAllowed("sensor-enable", 16)) {
            ARMBAT_LOG_INFO("Armbat", "sensors: enable queue %u slot %u rate %d", call.Arg(0),
                            slot, rate);
        }
        call.Return(0);
    });
    registry.Add("ASensorEventQueue_disableSensor", [](HleCall& call) {
        const std::shared_ptr<SensorQueue> queue = FindQueue(call.Arg(0));
        const int index = SensorIndex(call, call.Arg(1));
        if (queue == nullptr || index < 0) {
            call.Return(static_cast<std::uint32_t>(-EINVAL));
            return;
        }
        const std::uint32_t slot = static_cast<std::uint32_t>(index);
        bool removed = false;
        {
            const std::lock_guard lock(queue->mutex);
            const auto end = std::remove(queue->enabled.begin(), queue->enabled.end(), slot);
            removed = end != queue->enabled.end();
            queue->enabled.erase(end, queue->enabled.end());
            queue->rates.erase(slot);
        }
        // A sensor this queue never enabled holds no reference of its own, so
        // disabling it here would stop a sensor another queue is still using.
        if (!removed) {
            call.Return(0);
            return;
        }
        Post(queue, Command{CommandKind::Disable, slot, 0});
        if (LogAllowed("sensor-disable", 16)) {
            ARMBAT_LOG_INFO("Armbat", "sensors: disable queue %u slot %u", call.Arg(0), slot);
        }
        call.Return(0);
    });
    registry.Add("ASensorEventQueue_setEventRate", [](HleCall& call) {
        const std::shared_ptr<SensorQueue> queue = FindQueue(call.Arg(0));
        const int index = SensorIndex(call, call.Arg(1));
        const std::int32_t rate = static_cast<std::int32_t>(call.Arg(2));
        if (queue == nullptr || index < 0 || rate <= 0) {
            call.Return(static_cast<std::uint32_t>(-EINVAL));
            return;
        }
        const std::uint32_t slot = static_cast<std::uint32_t>(index);
        bool enabled = false;
        {
            const std::lock_guard lock(queue->mutex);
            // The period belongs to this queue: the host queue behind it carries
            // exactly this value, whatever other queues asked for.
            queue->rates[slot] = rate;
            enabled = std::find(queue->enabled.begin(), queue->enabled.end(), slot) !=
                      queue->enabled.end();
        }
        // Before the enable the value is only remembered; the enable command
        // carries it, so the order of the two calls does not matter.
        if (enabled) {
            Post(queue, Command{CommandKind::Rate, slot, rate});
        }
        if (LogAllowed("sensor-rate", 16)) {
            ARMBAT_LOG_INFO("Armbat", "sensors: rate queue %u slot %d -> %d", call.Arg(0), index,
                            rate);
        }
        call.Return(0);
    });
    registry.Add("ASensorEventQueue_hasEvents", [](HleCall& call) {
        const std::shared_ptr<SensorQueue> queue = FindQueue(call.Arg(0));
        if (queue == nullptr) {
            call.Return(static_cast<std::uint32_t>(-EINVAL));
            return;
        }
        const std::lock_guard lock(queue->mutex);
        // The header documents 1 for "events pending" and 0 for "none": an
        // archive that loops on a truthy answer would never leave the queue.
        call.Return(queue->events.empty() ? 0u : 1u);
    });
    registry.Add("ASensorEventQueue_getEvents", [](HleCall& call) {
        const std::shared_ptr<SensorQueue> queue = FindQueue(call.Arg(0));
        const std::uint32_t destination = call.Arg(1);
        const std::uint32_t limit = call.Arg(2);
        if (queue == nullptr || destination == 0 || limit == 0) {
            call.Return(0);
            return;
        }
        const std::lock_guard lock(queue->mutex);
        const std::size_t available = std::min<std::size_t>(limit, queue->events.size());
        if (available == 0) {
            // An empty queue must not leave its descriptor readable, or the
            // looper behind it is woken for nothing.
            ClearWake(queue.get());
            call.Return(0);
            return;
        }
        // The layout is identical on both sides: four 32-bit fields, the 64-bit
        // timestamp at offset 16, sixteen floats and the tail, with no padding
        // difference between the guest's ARMv7 and the host's ARM64.
        static_assert(sizeof(ASensorEvent) == 104, "ASensorEvent crosses both address spaces");
        std::size_t copied = 0;
        for (; copied < available; ++copied) {
            const std::uint32_t offset = static_cast<std::uint32_t>(copied * sizeof(ASensorEvent));
            if (!call.CopyOut(destination + offset, &queue->events[copied],
                              sizeof(ASensorEvent))) {
                break;
            }
        }
        // What did not fit stays for the next call.
        queue->events.erase(queue->events.begin(),
                            queue->events.begin() + static_cast<std::ptrdiff_t>(copied));
        if (queue->events.empty()) {
            ClearWake(queue.get());
        }
        call.Return(static_cast<std::uint32_t>(copied));
    });

    // The read-only sensor attributes differ only in which platform call answers
    // them; one table keeps the registrations from drifting apart.
    const std::pair<const char*, SensorField> fields[] = {
        {"ASensor_getName", SensorField::Name},
        {"ASensor_getVendor", SensorField::Vendor},
        {"ASensor_getType", SensorField::Type},
        {"ASensor_getHandle", SensorField::Handle},
        {"ASensor_getMinDelay", SensorField::MinDelay},
        {"ASensor_getResolution", SensorField::Resolution},
        {"ASensor_getReportingMode", SensorField::ReportingMode},
        {"ASensor_isWakeUpSensor", SensorField::WakeUp},
    };
    for (const auto& [name, field] : fields) {
        registry.Add(name, [field](HleCall& call) {
            call.Return(SensorValue(call, call.Arg(0), field));
        });
    }
}

void StopGuestSensors() {
    SensorState& state = State();
    std::vector<std::shared_ptr<SensorQueue>> queues;
    {
        const std::lock_guard lock(state.mutex);
        queues.reserve(state.queues.size());
        for (const auto& entry : state.queues) {
            queues.push_back(entry.second);
        }
        state.queues.clear();
    }
    for (const auto& queue : queues) {
        StopQueue(queue);
    }
    // The table's handles and strings live in the arena that is about to go
    // away, so a container started later in this process builds its own.
    const std::lock_guard lock(state.mutex);
    state.manager = nullptr;
    state.sensors.clear();
    state.list_address = 0;
    g_registry = nullptr;
}

}  // namespace armbat
