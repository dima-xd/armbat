#include "armbat/guest_stdio.h"

#include <functional>
#include <string_view>
#include <utility>

namespace armbat {
namespace {

StdioWriteSink& Sink() {
    static StdioWriteSink sink;
    return sink;
}

}  // namespace

StdioWriteSink SetStdioSink(StdioWriteSink sink) {
    StdioWriteSink previous = std::move(Sink());
    Sink() = std::move(sink);
    return previous;
}

void ForwardStdio(int fd, std::string_view text) {
    if (StdioWriteSink& sink = Sink(); sink) {
        sink(fd, text);
    }
}

}  // namespace armbat
