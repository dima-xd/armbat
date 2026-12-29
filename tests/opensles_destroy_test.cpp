// Checks that Destroy on an audio player waits for the buffer queue callback that
// is running, as on a device: a guest frees what the callback uses right after.
// The platform waits for its callback too, so a Destroy that is left to the
// callback's own thread never returns, and takes the audio thread with it.
#include <SLES/OpenSLES.h>
#include <SLES/OpenSLES_Android.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <initializer_list>
#include <string>
#include <thread>
#include <vector>

#include "armbat/a32_machine.h"
#include "armbat/guest_arena.h"
#include "armbat/hle.h"

namespace {

using namespace std::chrono_literals;

constexpr std::uint32_t kReturnTrap = 0x00001000;
constexpr std::uint32_t kStack = 0x00100000;
constexpr std::uint32_t kStackSize = 0x00010000;
constexpr std::uint32_t kData = 0x00200000;
constexpr std::uint32_t kDataSize = 0x00010000;
constexpr std::uint32_t kStubBase = 0x00e00000;
// Never executed: the runner below stands for the guest's callback.
constexpr std::uint32_t kCallback = 0x00001000;
constexpr std::uint32_t kPcm = 0x1000;       // offset in the data
constexpr std::uint32_t kPcmBytes = 0x1000;  // 46 ms of silence

int failures = 0;

void Check(bool condition, const char* what) {
    printf("  %s %s\n", condition ? "ok  " : "FAIL", what);
    fflush(stdout);
    if (!condition) {
        ++failures;
    }
}

// A guest that calls OpenSL ES the way a library does: through the tables.
class Guest {
public:
    bool Start() {
        if (!arena_.Ok() || !arena_.Map(kReturnTrap, 0x1000) ||
            !arena_.Map(kStack, kStackSize) || !arena_.Map(kData, kDataSize)) {
            return false;
        }
        const std::uint32_t halt = 0xEF000000u;  // svc #0
        memcpy(arena_.Ptr(kReturnTrap), &halt, sizeof(halt));
        machine_.SetReturnTrap(kReturnTrap);
        machine_.SetSp(kStack + kStackSize - 64);
        armbat::RegisterOpenslesFunctions(registry_);
        std::string error;
        return registry_.Prepare(&error);
    }

    std::uint32_t Call(const char* name, std::initializer_list<std::uint32_t> arguments) {
        return machine_.CallFunction(registry_.Resolve(name), arguments);
    }

    // Calls method `slot` of the interface or object at `self`.
    std::uint32_t Method(std::uint32_t self, std::uint32_t slot,
                         std::vector<std::uint32_t> arguments = {}) {
        arguments.insert(arguments.begin(), self);
        return machine_.CallFunction(Read(Read(self) + slot * 4), arguments);
    }

    std::uint32_t Put(std::uint32_t offset, std::initializer_list<std::uint32_t> words) {
        memcpy(arena_.Ptr(kData + offset), words.begin(), words.size() * 4);
        return kData + offset;
    }

    std::uint32_t PutId(std::uint32_t offset, SLInterfaceID id) {
        memcpy(arena_.Ptr(kData + offset), id, sizeof(*id));
        return kData + offset;
    }

    std::uint32_t Read(std::uint32_t address) {
        std::uint32_t value = 0;
        memcpy(&value, arena_.Ptr(address), sizeof(value));
        return value;
    }

    std::uint32_t Interface(std::uint32_t object, SLInterfaceID id) {
        const std::uint32_t out = Put(0x0, {0});
        return Method(object, 3, {PutId(0x10, id), out}) == SL_RESULT_SUCCESS ? Read(out) : 0;
    }

private:
    armbat::GuestArena arena_;
    armbat::A32Machine machine_{arena_};
    armbat::HleRegistry registry_{machine_, arena_, kStubBase};
};

std::atomic<int> entered{0};
std::atomic<int> left{0};

bool WaitFor(const std::atomic<int>& counter, int value) {
    for (int i = 0; i < 300 && counter < value; ++i) {
        std::this_thread::sleep_for(10ms);
    }
    return counter >= value;
}

// A playing 44.1 kHz mono player on `mix` with one buffer queued, or 0.
std::uint32_t Play(Guest& guest, std::uint32_t engine, std::uint32_t mix) {
    const std::uint32_t queue_locator =
        guest.Put(0x100, {SL_DATALOCATOR_ANDROIDSIMPLEBUFFERQUEUE, 2});
    const std::uint32_t format = guest.Put(
        0x110, {SL_DATAFORMAT_PCM, 1, SL_SAMPLINGRATE_44_1, SL_PCMSAMPLEFORMAT_FIXED_16,
                SL_PCMSAMPLEFORMAT_FIXED_16, SL_SPEAKER_FRONT_CENTER, SL_BYTEORDER_LITTLEENDIAN});
    const std::uint32_t source = guest.Put(0x130, {queue_locator, format});
    const std::uint32_t mix_locator = guest.Put(0x140, {SL_DATALOCATOR_OUTPUTMIX, mix});
    const std::uint32_t sink = guest.Put(0x150, {mix_locator, 0});
    const std::uint32_t id = guest.PutId(0x160, SL_IID_ANDROIDSIMPLEBUFFERQUEUE);
    const std::uint32_t ids = guest.Put(0x180, {id});
    const std::uint32_t required = guest.Put(0x190, {1});
    const std::uint32_t out = guest.Put(0x1a0, {0});
    if (guest.Method(engine, 2, {out, source, sink, 1, ids, required}) != SL_RESULT_SUCCESS) {
        return 0;
    }
    const std::uint32_t player = guest.Read(out);
    if (guest.Method(player, 0, {0}) != SL_RESULT_SUCCESS) {
        return 0;
    }
    const std::uint32_t play = guest.Interface(player, SL_IID_PLAY);
    const std::uint32_t queue = guest.Interface(player, SL_IID_ANDROIDSIMPLEBUFFERQUEUE);
    if (play == 0 || queue == 0 ||
        guest.Method(queue, 3, {kCallback, 0}) != SL_RESULT_SUCCESS ||
        guest.Method(queue, 0, {kData + kPcm, kPcmBytes}) != SL_RESULT_SUCCESS ||
        guest.Method(play, 0, {SL_PLAYSTATE_PLAYING}) != SL_RESULT_SUCCESS) {
        return 0;
    }
    return player;
}

}  // namespace

int main() {
    // A Destroy that hangs is the failure this test is for.
    alarm(30);
    Guest guest;
    if (!guest.Start()) {
        printf("  FAIL the guest does not start\n");
        return 1;
    }
    armbat::SetGuestCallRunner(
        [](std::uint32_t, const std::vector<std::uint32_t>&, std::uint32_t*) {
            ++entered;
            std::this_thread::sleep_for(300ms);
            ++left;
            return true;
        });

    const std::uint32_t out = guest.Put(0x20, {0});
    if (guest.Call("slCreateEngine", {out, 0, 0, 0, 0, 0}) != SL_RESULT_SUCCESS) {
        printf("  FAIL no engine\n");
        return 1;
    }
    const std::uint32_t engine_object = guest.Read(out);
    guest.Method(engine_object, 0, {0});
    const std::uint32_t engine = guest.Interface(engine_object, SL_IID_ENGINE);
    guest.Method(engine, 7, {out, 0, 0, 0});
    const std::uint32_t mix = guest.Read(out);
    guest.Method(mix, 0, {0});

    for (int round = 1; round <= 3; ++round) {
        const std::uint32_t player = Play(guest, engine, mix);
        Check(player != 0, "a player starts");
        if (player == 0 || !WaitFor(entered, round)) {
            Check(false, "its queue callback runs");
            return 1;
        }
        guest.Method(player, 6);
        Check(left == round, "Destroy returns after the running callback");
        Check(guest.Method(player, 2, {out}) == SL_RESULT_PARAMETER_INVALID,
              "a destroyed player is refused");
    }
    guest.Method(mix, 6);
    guest.Method(engine_object, 6);
    Check(guest.Method(engine_object, 2, {out}) == SL_RESULT_PARAMETER_INVALID,
          "a destroyed engine is refused");

    armbat::SetGuestCallRunner(nullptr);
    printf(failures == 0 ? "PASS\n" : "FAIL %d\n", failures);
    return failures == 0 ? 0 : 1;
}
