#pragma once

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>

class NrDiagLogWriter {
public:
    NrDiagLogWriter(size_t maxBytes = 100u * 1024u * 1024u,
                    size_t compactThreshold = 98u * 1024u * 1024u,
                    size_t headKeep = 64u * 1024u,
                    size_t tailKeep = 50u * 1024u * 1024u)
        : maxBytes_(maxBytes), compactThreshold_(compactThreshold),
          headKeep_(headKeep), tailKeep_(tailKeep) {}
    ~NrDiagLogWriter() { Close(); }

    NrDiagLogWriter(const NrDiagLogWriter&) = delete;
    NrDiagLogWriter& operator=(const NrDiagLogWriter&) = delete;

    bool Open(const std::string& path, bool append) {
        Close();
        stopped_ = false;
        path_ = path;
        bytes_ = 0;
        if (path_.empty()) return false;
        if (append) {
            ULONGLONG size = 0;
            if (!FileSize(path_, size)) {
                const DWORD error = GetLastError();
                if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND) {
                    stopped_ = true;
                    return false;
                }
            } else {
                bytes_ = (size_t)size;
                if (bytes_ >= compactThreshold_) {
                    if (!Compact()) return false;
                    return true;
                }
            }
        }
        file_ = _fsopen(path_.c_str(), append ? "ab" : "wb", _SH_DENYNO);
        if (!file_) return false;
        if (!append) bytes_ = 0;
        return true;
    }

    void Close() {
        if (file_) fclose(file_);
        file_ = nullptr;
    }

    bool Write(const char* data, size_t size) {
        if (stopped_ || !data || size == 0) return false;
        if (!file_ && !Open(path_, true)) return false;
        if (bytes_ >= compactThreshold_ || size > maxBytes_ - (std::min)(bytes_, maxBytes_)) {
            if (!Compact() || size > maxBytes_ - (std::min)(bytes_, maxBytes_)) {
                stopped_ = true;
                Close();
                return false;
            }
        }
        const size_t wrote = fwrite(data, 1, size, file_);
        const bool flushed = fflush(file_) == 0;
        bytes_ += wrote;
        if (wrote != size || !flushed) {
            stopped_ = true;
            Close();
            return false;
        }
        return true;
    }

    size_t Bytes() const { return bytes_; }
    bool Opened() const { return file_ != nullptr || stopped_; }
    bool Stopped() const { return stopped_; }

protected:
    void Stop() { stopped_ = true; }
    virtual bool Compact() {
        Close();
        if (path_.empty()) return false;
        FILE* src = _fsopen(path_.c_str(), "rb", _SH_DENYNO);
        if (!src) { stopped_ = true; return false; }
        const std::string tmpPath = path_ + ".compact.tmp";
        FILE* dst = _fsopen(tmpPath.c_str(), "wb", _SH_DENYNO);
        if (!dst) {
            fclose(src);
            stopped_ = true;
            return false;
        }

        ULONGLONG sourceBytes = 0;
        bool ok = FileSize(path_, sourceBytes);
        if (!ok) {
            fclose(src);
            fclose(dst);
            DeleteFileA(tmpPath.c_str());
            stopped_ = true;
            return false;
        }
        const size_t headWant = (size_t)(std::min<ULONGLONG>)(sourceBytes, headKeep_);
        std::string head(headWant, '\0');
        size_t headGot = headWant ? fread(head.data(), 1, headWant, src) : 0;
        if (headGot != headWant) ok = false;
        size_t headEnd = headGot;
        while (headEnd > 0 && head[(size_t)headEnd - 1] != '\n') --headEnd;

        ULONGLONG tailStart = sourceBytes > tailKeep_ ? sourceBytes - tailKeep_ : 0;
        tailStart = (std::max<ULONGLONG>)(tailStart, headEnd);
        if (ok && tailStart < sourceBytes && _fseeki64(src, (__int64)tailStart, SEEK_SET) == 0) {
            char probe[4096];
            const size_t got = fread(probe, 1, sizeof(probe), src);
            for (size_t i = 0; i < got; ++i) {
                if (probe[i] == '\n') { tailStart += i + 1; break; }
            }
        } else if (ok) {
            ok = false;
        }

        static constexpr char kMarker[] =
            "\r\n===== [xess_proxy.log] 旧日志已裁剪（保留启动头部 + 最新日志，严守体积上限）=====\r\n";
        ok = ok && WritePart(dst, head.data(), headEnd) && WritePart(dst, kMarker, sizeof(kMarker) - 1);
        if (ok && _fseeki64(src, (__int64)tailStart, SEEK_SET) == 0) {
            std::string copy(256u * 1024u, '\0');
            for (;;) {
                const size_t got = fread(copy.data(), 1, copy.size(), src);
                if (got && !WritePart(dst, copy.data(), got)) { ok = false; break; }
                if (got < copy.size()) {
                    if (ferror(src)) ok = false;
                    break;
                }
            }
        } else {
            ok = false;
        }
        if (fflush(dst) != 0) ok = false;
        if (fclose(dst) != 0) ok = false;
        fclose(src);
        if (ok && !MoveFileExA(tmpPath.c_str(), path_.c_str(),
                               MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) ok = false;
        if (!ok) {
            DeleteFileA(tmpPath.c_str());
            stopped_ = true;
            return false;
        }
        file_ = _fsopen(path_.c_str(), "ab", _SH_DENYNO);
        ULONGLONG compactedBytes = 0;
        if (!FileSize(path_, compactedBytes)) {
            Close();
            stopped_ = true;
            return false;
        }
        bytes_ = (size_t)compactedBytes;
        if (!file_ || bytes_ > maxBytes_) {
            Close();
            stopped_ = true;
            return false;
        }
        return true;
    }

private:
    static bool WritePart(FILE* file, const char* data, size_t size) {
        return size == 0 || fwrite(data, 1, size, file) == size;
    }

    static bool FileSize(const std::string& path, ULONGLONG& size) {
        WIN32_FILE_ATTRIBUTE_DATA fad{};
        if (!GetFileAttributesExA(path.c_str(), GetFileExInfoStandard, &fad)) return false;
        size = ((ULONGLONG)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
        return true;
    }

    std::string path_;
    FILE* file_ = nullptr;
    size_t bytes_ = 0;
    size_t maxBytes_;
    size_t compactThreshold_;
    size_t headKeep_;
    size_t tailKeep_;
    bool stopped_ = false;
};
