// C stdio through the HLE layer: buffered files, line access, positioning and
// formatted output. The host never sees a guest FILE* as a pointer, so every
// call here goes through the handle table.

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

// wb: fwrite + fprintf + ftell; rb: fgets + fseek + ftell. Returns the final
// file size, or a negative error code.
int lib_stdio_roundtrip(const char* path) {
    FILE* file = fopen(path, "wb");
    if (file == NULL) {
        return -1;
    }
    if (fwrite("line one\n", 1, 9, file) != 9) {
        fclose(file);
        return -2;
    }
    if (fprintf(file, "value=%d\n", 42) != 9) {
        fclose(file);
        return -3;
    }
    const long position = ftell(file);
    fclose(file);
    if (position != 18) {
        return -4;
    }

    file = fopen(path, "rb");
    if (file == NULL) {
        return -5;
    }
    char line[32] = {0};
    if (fgets(line, sizeof(line), file) == NULL) {
        fclose(file);
        return -6;
    }
    if (strcmp(line, "line one\n") != 0) {
        fclose(file);
        return -7;
    }
    if (fseek(file, 0, SEEK_END) != 0) {
        fclose(file);
        return -8;
    }
    const long size = ftell(file);
    if (feof(file) != 0) {
        fclose(file);
        return -9;
    }
    fclose(file);
    return (int)size;
}

// Reads past the end so fread reports a short count and feof becomes true.
int lib_stdio_eof(const char* path) {
    FILE* file = fopen(path, "rb");
    if (file == NULL) {
        return -1;
    }
    char buffer[64];
    while (fread(buffer, 1, sizeof(buffer), file) > 0) {
    }
    const int at_end = feof(file);
    fclose(file);
    return at_end;
}

// A missing file must leave ENOENT in the guest errno cell.
int lib_stdio_missing(void) {
    FILE* file = fopen("/nonexistent/armbat-stdio", "rb");
    if (file != NULL) {
        fclose(file);
        return -1;
    }
    return errno;
}

int lib_stdio_printf(const char* label) {
    return printf("guest printf %s %d %08x %.1f\n", label, -7, 0xbeefu, 3.5);
}

// fprintf(stdout, ...) also proves that the imported `stdout` variable holds a
// usable FILE*: the value is loaded from a data cell, not from a function stub.
int lib_stdio_fprintf(const char* label) {
    return fprintf(stdout, "guest fprintf %s\n", label);
}

int lib_stdio_puts(const char* label) {
    if (puts(label) < 0) {
        return -1;
    }
    if (fputs("tail\n", stdout) < 0) {
        return -2;
    }
    if (fputc('!', stdout) < 0) {
        return -3;
    }
    return 0;
}

int lib_stdio_strerror_len(void) {
    return (int)strlen(strerror(ENOENT));
}

// A va_list is a pointer to the AAPCS argument block; the host walks that memory
// instead of the registers the direct-call path uses.
int lib_stdio_vformat(char* buffer, int size, const char* format, ...) {
    va_list args;
    va_start(args, format);
    const int written = vsnprintf(buffer, (size_t)size, format, args);
    va_end(args);
    return written;
}

int lib_stdio_vfprintf_stdout(const char* format, ...) {
    va_list args;
    va_start(args, format);
    const int written = vfprintf(stdout, format, args);
    va_end(args);
    return written;
}

// A 64-bit vararg in the middle of the list: the guest compiler places the double
// at an 8-byte boundary inside the argument block, and the host must skip the
// padding word to find it.
int lib_stdio_vformat_double(char* buffer, int size) {
    return lib_stdio_vformat(buffer, size, "%.2f|%d", 1.25, 9);
}

// The host decodes `&__sF[n]` with a hardcoded stride; this reports the guest's
// own sizeof(FILE) so a bionic change cannot silently break stdout.
int lib_stdio_file_size(void) {
    return (int)sizeof(FILE);
}

// A buffered read must keep the position known to ftell, and fseeko must move
// it back before the next read. This is the sequence an old bionic zip reader
// uses when walking an archive.
int lib_stdio_seek_after_read(const char* path) {
    FILE* file = fopen(path, "rb");
    if (file == NULL) {
        return -1;
    }
    char buffer[8] = {0};
    if (fread(buffer, 1, 5, file) != 5 || memcmp(buffer, "line ", 5) != 0) {
        fclose(file);
        return -2;
    }
    if (ftell(file) != 5) {
        fclose(file);
        return -3;
    }
    if (fseeko(file, 2, SEEK_SET) != 0) {
        fclose(file);
        return -4;
    }
    if (ftell(file) != 2) {
        fclose(file);
        return -5;
    }
    memset(buffer, 0, sizeof(buffer));
    if (fread(buffer, 1, 4, file) != 4 || memcmp(buffer, "ne o", 4) != 0) {
        fclose(file);
        return -6;
    }
    fclose(file);
    return 1;
}

// fdopen starts from the descriptor's current offset, not from zero, and ftell
// must include that offset.
int lib_stdio_fdopen_position(const char* path) {
    const int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return -1;
    }
    if (lseek(fd, 5, SEEK_SET) != 5) {
        close(fd);
        return -2;
    }
    FILE* file = fdopen(fd, "rb");
    if (file == NULL) {
        close(fd);
        return -3;
    }
    char buffer[4] = {0};
    if (fread(buffer, 1, 4, file) != 4 || memcmp(buffer, "one\n", 4) != 0) {
        fclose(file);
        return -4;
    }
    const long position = ftell(file);
    fclose(file);
    return (int)position;
}

// Mode "a" on fdopen must append even when the original descriptor was opened
// without O_APPEND.
int lib_stdio_fdopen_append(const char* path) {
    const int fd = open(path, O_RDWR);
    if (fd < 0) {
        return -1;
    }
    if (lseek(fd, 0, SEEK_SET) != 0) {
        close(fd);
        return -2;
    }
    FILE* file = fdopen(fd, "a");
    if (file == NULL) {
        close(fd);
        return -3;
    }
    if (fwrite("ADD", 1, 3, file) != 3) {
        fclose(file);
        return -4;
    }
    if (fclose(file) != 0) {
        return -5;
    }
    return 1;
}

// A pipe is not seekable; fseek must fail with ESPIPE instead of pretending
// the position moved.
int lib_stdio_pipe_seek_errno(void) {
    int fds[2] = {-1, -1};
    if (pipe(fds) != 0) {
        return -1;
    }
    FILE* reader = fdopen(fds[0], "rb");
    if (reader == NULL) {
        close(fds[0]);
        close(fds[1]);
        return -2;
    }
    errno = 0;
    const int result = fseek(reader, 0, SEEK_SET);
    const int error = errno;
    fclose(reader);
    close(fds[1]);
    return result != 0 && error == ESPIPE ? 1 : -3;
}
