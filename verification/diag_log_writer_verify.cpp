#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <cstdio>
#include <string>

#include "nr_diag_log_writer.h"

static bool Expect(bool condition, const char* label) {
    std::printf("[%s] %s\n", condition ? "PASS" : "FAIL", label);
    return condition;
}

static size_t FileSize(const std::string& path) {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExA(path.c_str(), GetFileExInfoStandard, &fad)) return 0;
    return (size_t)(((ULONGLONG)fad.nFileSizeHigh << 32) | fad.nFileSizeLow);
}

class CountingWriter : public NrDiagLogWriter {
public:
    using NrDiagLogWriter::NrDiagLogWriter;
    int compactions = 0;
protected:
    bool Compact() override {
        ++compactions;
        return NrDiagLogWriter::Compact();
    }
};

class FailingWriter : public NrDiagLogWriter {
public:
    using NrDiagLogWriter::NrDiagLogWriter;
protected:
    bool Compact() override {
        Stop();
        return false;
    }
};

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    const std::string path = argv[1];
    DeleteFileA(path.c_str());
    DeleteFileA((path + ".compact.tmp").c_str());
    bool ok = true;
    {
        NrDiagLogWriter writer(256, 384, 16, 32);
        ok = Expect(writer.Open(path, false), "open binary log") && ok;
        const std::string first(254, 'a');
        ok = Expect(writer.Write(first.c_str(), first.size()), "write below limit") && ok;
        ok = Expect(writer.Write("\r\n", 2) && writer.Bytes() == 256 && FileSize(path) == 256,
                    "actual CRLF bytes reach exact limit") && ok;
        ok = Expect(writer.Write("b", 1) && !writer.Stopped() && FileSize(path) <= 256,
                    "post-limit write compacts before crossing limit") && ok;
    }
    {
        FailingWriter writer(128, 96, 16, 32);
        ok = Expect(writer.Open(path, false), "open compaction-failure log") && ok;
        const std::string data(96, 'x');
        ok = Expect(writer.Write(data.c_str(), data.size()), "fill to compaction threshold") && ok;
        const size_t before = FileSize(path);
        ok = Expect(!writer.Write("y", 1) && writer.Stopped() && FileSize(path) == before,
                    "failed compaction preserves file and stops writing") && ok;
        ok = Expect(!writer.Write("z", 1) && FileSize(path) == before,
                    "failed compaction does not retry in a write loop") && ok;
    }
    {
        CountingWriter writer(512, 200, 16, 32);
        ok = Expect(writer.Open(path, false), "open append-compaction log") && ok;
        const std::string data(200, 'r');
        ok = Expect(writer.Write(data.c_str(), data.size()), "fill append-compaction source") && ok;
        writer.Close();
        ok = Expect(writer.Open(path, true) && writer.compactions == 1,
                    "append open compacts exactly once without reopening a live handle") && ok;
        ok = Expect(writer.Write("s", 1) && writer.compactions == 1 && !writer.Stopped(),
                    "write after append compaction uses the existing handle") && ok;
        writer.Close();
        ok = Expect(writer.Open(path, true) && !writer.Stopped(),
                    "reopen after successful append compaction") && ok;
    }
    DeleteFileA(path.c_str());
    DeleteFileA((path + ".compact.tmp").c_str());
    std::printf("%s\n", ok ? "ALL DIAG LOG WRITER CHECKS PASSED" : "DIAG LOG WRITER CHECKS FAILED");
    return ok ? 0 : 1;
}
