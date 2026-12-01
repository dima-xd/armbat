/*
 * The trust-zone entry points an NVIDIA build links against.
 *
 * They belong to the system image of NVIDIA's own hardware: libnvsi.so lists
 * libtsec_wrapper.so in DT_NEEDED and calls these names to move a payload into
 * a secure world. A device without that image cannot even load the library,
 * because the linker refuses a dependency it cannot find, so the container
 * answers the names instead.
 *
 * A channel is reported as unavailable, never as opened: returning success
 * would hand the caller a handle that names nothing, and the first use of it
 * would fault. Memory bookkeeping is the exception, because there is no handle
 * to fail on and the caller only needs an address it will never write through.
 */

#include <errno.h>
#include <stdint.h>

#define ARMBAT_TSEC_UNAVAILABLE(name) \
    uint32_t name(void) { return (uint32_t)-ENODEV; }

ARMBAT_TSEC_UNAVAILABLE(TSecMemWrite)
ARMBAT_TSEC_UNAVAILABLE(TSecStopStreamingAndFlush)
ARMBAT_TSEC_UNAVAILABLE(TSecOpenChannel)
ARMBAT_TSEC_UNAVAILABLE(TSecCloseChannel)
ARMBAT_TSEC_UNAVAILABLE(TSecWriteToStream)
ARMBAT_TSEC_UNAVAILABLE(TSecWriteToStreamReloc)
ARMBAT_TSEC_UNAVAILABLE(TSecInitStream)
ARMBAT_TSEC_UNAVAILABLE(TSecCloseStream)
ARMBAT_TSEC_UNAVAILABLE(TSecStartStreaming)
ARMBAT_TSEC_UNAVAILABLE(TSecStreamWait)

uint32_t TSecMemAlloc(void) { return 0; }
uint32_t TSecMemFree(void) { return 0; }

/* The build the library expects to be talking to; nothing reads the string
 * itself, it only has to exist and to look like the part it asks for. */
const char* TSecGetTegraVersion(void) { return "t114"; }
