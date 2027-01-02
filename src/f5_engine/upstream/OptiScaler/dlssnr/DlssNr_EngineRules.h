#pragma once
// Engine sets: a folder in OptiScaler\nr_kernels whose set.txt says engine=nvfp4, engine=int8 or engine=fp8 is not
// applied to the model DLL by the forwarder. It holds its own plugin DLL that runs Model A for the passes on Preset A,
// and Model B (the small network) for the passes on Preset B when an INT8 set carries its files (ModelFor).
// The kind (what the engine computes in) decides which GPU may run it, whether the ViT bottleneck can be reused and the
// words the player reads. Plain rules, no config and no ImGui, so tests/nr_engine_rules_smoke.cpp runs them: the
// manifest, which weights names it offers, which GPU it refuses, which pass the engine runs, how often the ViT
// bottleneck is reused, and the words of the status lines.

#include "DlssNr_WeightsRules.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace DlssNr::EngineRules
{
struct File
{
    std::string path; // relative to the set's folder (or to the files_from folder), forward slashes
    unsigned long long size = 0;
    uint32_t crc = 0;
    std::vector<int> weights; // needed only by these weights numbers; empty = every weights name needs it
};

// What an engine set computes in. The pack folder inside the set is named like the kind.
enum class Kind
{
    Nvfp4 = 0, // 4-bit weights, RTX 50
    Int8 = 1,  // 8-bit integer, RTX 30 and newer
    Fp8 = 2    // 8-bit float, RTX 30 and newer
};

inline const char* KindName(Kind k) { return k == Kind::Int8 ? "int8" : k == Kind::Fp8 ? "fp8" : "nvfp4"; }
inline const char* KindLabel(Kind k) { return k == Kind::Int8 ? "INT8" : k == Kind::Fp8 ? "FP8" : "NVFP4"; }
inline const char* KindGpuNeed(Kind k) { return k == Kind::Nvfp4 ? "an RTX 50 GPU" : "an RTX 30 or newer GPU"; }
// Only the 4-bit plan hands the plugin its ViT launches by name, so only it can skip them
inline bool KindHasReuse(Kind k) { return k == Kind::Nvfp4; }
// INT8 and FP8 keep the records of every weights name they ran on the GPU (hundreds of MB each) until their objects of
// the device are released, so a change of weights waits for the old ones to go (EngineRouter::Router::HoldCreate)
inline bool KindHoldsWeights(Kind k) { return k != Kind::Nvfp4; }

inline bool KindFromName(std::string_view name, Kind& out)
{
    if (name == "nvfp4")
        out = Kind::Nvfp4;
    else if (name == "int8")
        out = Kind::Int8;
    else if (name == "fp8")
        out = Kind::Fp8;
    else
        return false;
    return true;
}

struct Manifest
{
    bool valid = false;
    std::string error;       // why not valid, in plain words
    bool needsNewer = false; // an engine kind or manifest format this OptiScaler does not know (not a damaged set)
    std::string name;
    std::string engine; // "nvfp4", "int8" or "fp8"
    Kind kind = Kind::Nvfp4;
    std::string dll; // plain file name of the plugin, one of the listed files
    std::string source;
    std::string
        filesFrom; // a plain folder name in the OptiScaler folder that holds the set's files; empty = the set's own
    std::string hostVersion;  // the host release the plugin is built from ("v0.10.3.2")
    std::string filesVersion; // the release the listed files come from; the host's when the list names none
    std::vector<std::pair<std::string, int>>
        weights; // the names the weights combo lists, and the set number each means
    std::vector<File> files;
    // Model B (the small network) of an INT8 set: its weights number and its files, which sit in the set's own folder
    // under modelB/ (also for a files_from set). Both keys or neither.
    bool hasModelB = false;
    int modelB = 0;
    std::vector<File> filesB;
    // The Model B keys had a fault (the set is still valid, Model A runs, Preset B stays on the DLL): what it was, for
    // the log. Empty = no fault or no Model B keys.
    std::string modelBWarning;

    unsigned long long TotalBytes() const
    {
        unsigned long long total = 0;
        for (const File& f : files)
            total += f.size;
        return total;
    }
    unsigned long long TotalBytesB() const
    {
        unsigned long long total = 0;
        for (const File& f : filesB)
            total += f.size;
        return total;
    }
};

inline std::string_view Trim(std::string_view s)
{
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r'))
        s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r'))
        s.remove_suffix(1);
    return s;
}

inline bool EqualsNoCase(std::string_view a, std::string_view b)
{
    return a.size() == b.size() &&
           std::equal(a.begin(), a.end(), b.begin(), [](char l, char r)
                      { return std::tolower((unsigned char) l) == std::tolower((unsigned char) r); });
}

// A relative path inside the set's folder: no drive, no leading separator, no ".." or "." part, no control characters.
// Returns the path with forward slashes, empty if it is not acceptable.
inline std::string SafeRelativePath(std::string_view raw)
{
    std::string path(raw);
    std::replace(path.begin(), path.end(), '\\', '/');
    if (path.empty() || path.size() > 200 || path.front() == '/' || path.back() == '/' ||
        path.find(':') != std::string::npos || path.find_first_of("*?\"<>|") != std::string::npos)
        return {};
    // ASCII only: a name in another script is not one the manifests of our sets use, and the file check compares bytes
    for (char c : path)
        if ((unsigned char) c < 32 || (unsigned char) c > 126)
            return {};
    size_t at = 0;
    while (at <= path.size())
    {
        const size_t next = path.find('/', at);
        const std::string_view part = std::string_view(path).substr(at, next == std::string::npos ? next : next - at);
        if (part.empty() || part == "." || part == ".." || part.back() == ' ' || part.back() == '.')
            return {};
        if (next == std::string::npos)
            break;
        at = next + 1;
    }
    return path;
}

// A plain name: letters, digits, space, '-', '_', '+', '(' , ')' and '.' (not at the end), nothing a path could be
// built from
inline bool PlainName(std::string_view name)
{
    if (name.empty() || name.size() > 40 || name.front() == ' ' || name.back() == ' ' || name.back() == '.' ||
        name.find("..") != std::string_view::npos)
        return false;
    return std::all_of(name.begin(), name.end(),
                       [](char c)
                       {
                           return std::isalnum((unsigned char) c) || c == ' ' || c == '-' || c == '_' || c == '.' ||
                                  c == '(' || c == ')' || c == '+';
                       });
}

inline bool ParseUnsigned(std::string_view text, unsigned long long& out, int base = 10)
{
    text = Trim(text);
    if (text.empty())
        return false;
    const auto r = std::from_chars(text.data(), text.data() + text.size(), out, base);
    return r.ec == std::errc() && r.ptr == text.data() + text.size();
}

// The "w=1,2" tag of a file line: the weights numbers (0 to 13, the same limit as the weights lines) that need the file
inline bool ParseWeightsTag(std::string_view tag, std::vector<int>& out)
{
    tag = Trim(tag);
    if (tag.rfind("w=", 0) != 0)
        return false;
    tag.remove_prefix(2);
    size_t at = 0;
    while (true)
    {
        const size_t comma = tag.find(',', at);
        unsigned long long n = 0;
        if (!ParseUnsigned(tag.substr(at, comma == std::string_view::npos ? comma : comma - at), n) || n > 13)
            return false;
        out.push_back((int) n);
        if (comma == std::string_view::npos)
            return true;
        at = comma + 1;
    }
}

// True when the manifest asks for an engine (the forwarder never sees such a set)
inline bool IsEngineManifest(std::string_view text)
{
    size_t at = 0;
    while (at < text.size())
    {
        size_t end = text.find('\n', at);
        if (end == std::string_view::npos)
            end = text.size();
        const std::string_view line = Trim(text.substr(at, end - at));
        at = end + 1;
        const size_t eq = line.find('=');
        if (eq != std::string_view::npos && EqualsNoCase(Trim(line.substr(0, eq)), "engine") &&
            !Trim(line.substr(eq + 1)).empty())
            return true;
    }
    return false;
}

// set.txt of an engine set: key=value lines, '#' starts a comment line.
//   format=1 or 2  name=...  engine=nvfp4|int8|fp8  engine_dll=<plugin DLL file name>  source=...
//   weights.<Name>=<set number>     the names the weights combo lists while this set is chosen
//   file.<n>=<relative path>|<size>|<CRC32 in hex>[|w=<n>,<n>]
//       every file of the set, the plugin DLL included. w= says which weights numbers need the file (none: all).
//   files_from=<folder>  host_version=<release>   the files are not in the set's folder but in this one folder of the
//       OptiScaler folder (a third party's, put there by the player); the plugin DLL stays in the set's folder and is
//       not listed. The DLL must answer the same host release (nr_engine_host_version).
//   files_version=<release>   the release the files come from, when only its files are newer than the host source. An
//       OptiScaler from before this key reads such a list too (it names the host release in its texts).
//   model_b=<weights number>  fileb.<n>=modelB/<file>|<size>|<CRC32>   INT8 only: the small network's plan and records,
//       in the set's own folder. An OptiScaler from before these keys ignores both (unknown keys), so the set still
//       runs Preset A there. Model B's kernels are the set's normal ones (the pack folder). The list must hold
//       modelB/modelB_i8.plan and modelB/int8_set<model_b>.bin and .txt. Any fault in these keys means a set without
//       Model B (modelBWarning says why): the set stays valid and Model A runs, as it does in the older OptiScaler.
inline Manifest ParseManifest(std::string_view text)
{
    Manifest m;
    auto fail = [&](const std::string& why)
    {
        m.valid = false;
        m.error = why;
        return m;
    };
    int format = 0;
    bool modelBSeen = false;
    std::string modelBFault; // the first fault in the Model B keys (they never make the set invalid)
    size_t at = 0;
    while (at < text.size())
    {
        size_t end = text.find('\n', at);
        if (end == std::string_view::npos)
            end = text.size();
        const std::string_view line = Trim(text.substr(at, end - at));
        at = end + 1;
        if (line.empty() || line.front() == '#')
            continue;
        const size_t eq = line.find('=');
        if (eq == std::string_view::npos)
            return fail("a line without '='");
        const std::string key(Trim(line.substr(0, eq)));
        const std::string value(Trim(line.substr(eq + 1)));
        if (key == "format")
        {
            unsigned long long v = 0;
            // 1 = the set holds its own files, 2 = the files are in a folder of the OptiScaler folder (files_from). An
            // OptiScaler from before files_from answers format 2 with "needs a newer OptiScaler" instead of calling the
            // set damaged; both are read here.
            if (!ParseUnsigned(value, v) || (v != 1 && v != 2))
            {
                fail("unknown manifest format");
                m.needsNewer = v > 2; // a later format of the same file: an older OptiScaler cannot read it
                return m;
            }
            format = (int) v;
        }
        else if (key == "name")
            m.name = value;
        else if (key == "engine")
            m.engine = value;
        else if (key == "engine_dll")
            m.dll = value;
        else if (key == "source")
            m.source = value;
        else if (key == "files_from")
        {
            if (!PlainName(value))
                return fail("the files_from folder is not a plain folder name");
            m.filesFrom = value;
        }
        else if (key == "host_version")
        {
            if (!PlainName(value))
                return fail("the host_version is not usable");
            m.hostVersion = value;
        }
        else if (key == "files_version")
        {
            if (!PlainName(value))
                return fail("the files_version is not usable");
            m.filesVersion = value;
        }
        else if (key.rfind("weights.", 0) == 0)
        {
            const std::string label = key.substr(8);
            unsigned long long number = 0;
            if (!PlainName(label) || !ParseUnsigned(value, number) || number > 13)
                return fail("a weights line that is not usable");
            m.weights.emplace_back(label, (int) number);
        }
        else if (key.rfind("file.", 0) == 0 || key.rfind("fileb.", 0) == 0)
        {
            const bool modelBFile = key.front() == 'f' && key[4] == 'b';
            const char* problem = nullptr;
            const size_t bar1 = value.find('|');
            const size_t bar2 = bar1 == std::string::npos ? bar1 : value.find('|', bar1 + 1);
            const size_t bar3 = bar2 == std::string::npos ? bar2 : value.find('|', bar2 + 1);
            File f;
            unsigned long long crc = 0;
            if (bar2 == std::string::npos)
                problem = "a file line that is not usable";
            else
            {
                f.path = SafeRelativePath(value.substr(0, bar1));
                if (f.path.empty() || !ParseUnsigned(value.substr(bar1 + 1, bar2 - bar1 - 1), f.size) ||
                    !ParseUnsigned(bar3 == std::string::npos ? value.substr(bar2 + 1)
                                                             : value.substr(bar2 + 1, bar3 - bar2 - 1),
                                   crc, 16) ||
                    crc > 0xFFFFFFFFull)
                    problem = "a file line that is not usable";
                else if (bar3 != std::string::npos &&
                         (modelBFile || !ParseWeightsTag(value.substr(bar3 + 1), f.weights)))
                    problem = "a file line that is not usable";
                // Model B's files all sit in modelB/ beside the plugin: a path out of it would read another file
                else if (modelBFile && f.path.rfind("modelB/", 0) != 0)
                    problem = "a Model B file outside the modelB folder";
            }
            if (problem != nullptr)
            {
                if (!modelBFile)
                    return fail(problem);
                if (modelBFault.empty())
                    modelBFault = problem;
                continue; // never read: a path that is not safe is dropped with the rest of Model B
            }
            f.crc = (uint32_t) crc;
            (modelBFile ? m.filesB : m.files).push_back(std::move(f));
        }
        else if (key == "model_b")
        {
            unsigned long long number = 0;
            // the INT8 host's weights numbers are 1 to 7
            if (modelBSeen || !ParseUnsigned(value, number) || number < 1 || number > 7)
            {
                if (modelBFault.empty())
                    modelBFault = "a model_b line that is not usable";
            }
            else
            {
                modelBSeen = true;
                m.modelB = (int) number;
            }
        }
        // other keys (format notes, gpu, ...) are for people
    }
    if (format == 0)
        return fail("no manifest format");
    if (!KindFromName(m.engine, m.kind))
    {
        fail("unknown engine");
        m.needsNewer = true; // a kind a newer OptiScaler may run
        return m;
    }
    if (!PlainName(m.name) || m.dll.empty() || m.dll.find_first_of("\\/:") != std::string::npos ||
        SafeRelativePath(m.dll).empty() ||
        !EqualsNoCase(m.dll.substr(m.dll.size() >= 4 ? m.dll.size() - 4 : 0), ".dll"))
        return fail("the engine DLL name is not usable");
    if (m.weights.empty() || m.files.empty())
        return fail("no weights or no files");
    for (size_t i = 0; i < m.weights.size(); ++i)
        for (size_t j = i + 1; j < m.weights.size(); ++j)
            if (EqualsNoCase(m.weights[i].first, m.weights[j].first))
                return fail("a weights name twice");
    // A set with its files in another folder names the host release it was made for and does not list its own plugin
    if (!m.filesFrom.empty() && m.hostVersion.empty())
        return fail("files_from without host_version");
    if (m.filesVersion.empty())
        m.filesVersion = m.hostVersion;
    bool dllListed = !m.filesFrom.empty();
    for (size_t i = 0; i < m.files.size(); ++i)
    {
        dllListed = dllListed || EqualsNoCase(m.files[i].path, m.dll);
        for (size_t j = i + 1; j < m.files.size(); ++j)
            if (EqualsNoCase(m.files[i].path, m.files[j].path))
                return fail("a file twice");
    }
    if (!dllListed)
        return fail("the engine DLL is not among the files");
    // Model B: the weights number and its three files, on the INT8 engine only, none of them also in the other list.
    // Any fault leaves the set valid without Model B (an OptiScaler from before the keys reads it the same way).
    if (modelBFault.empty() && (modelBSeen != !m.filesB.empty()))
        modelBFault = "model_b and fileb lines go together";
    if (modelBFault.empty() && modelBSeen)
    {
        if (m.kind != Kind::Int8)
            modelBFault = "Model B files need the INT8 engine";
        const std::string stem = "modelB/int8_set" + std::to_string(m.modelB);
        bool plan = false, bin = false, txt = false;
        for (size_t i = 0; i < m.filesB.size() && modelBFault.empty(); ++i)
        {
            for (size_t j = i + 1; j < m.filesB.size(); ++j)
                if (EqualsNoCase(m.filesB[i].path, m.filesB[j].path))
                    modelBFault = "a Model B file twice";
            for (const File& other : m.files)
                if (EqualsNoCase(m.filesB[i].path, other.path))
                    modelBFault = "a Model B file is also a Model A file";
            plan = plan || EqualsNoCase(m.filesB[i].path, "modelB/modelB_i8.plan");
            bin = bin || EqualsNoCase(m.filesB[i].path, stem + ".bin");
            txt = txt || EqualsNoCase(m.filesB[i].path, stem + ".txt");
        }
        if (modelBFault.empty() && !(plan && bin && txt))
            modelBFault = "the Model B list lacks modelB_i8.plan or the int8_set files of its weights number";
    }
    if (!modelBFault.empty())
    {
        m.filesB.clear();
        m.modelB = 0;
        m.modelBWarning = modelBFault;
    }
    else
        m.hasModelB = modelBSeen;
    m.valid = true;
    return m;
}

// What the saved [DlssNr] WeightsSetA value means in this set, one rule for the combo, its help and the lines under it.
// A listed name runs itself. An empty or unknown value runs the set's default entry: "Original" when the set lists it
// (a set of one weights family such as the FP8 pack has none), else the first listed one.
struct WeightsPick
{
    std::string name;          // the entry that runs (the manifest's spelling)
    int number = 0;            // its set number
    bool chosenListed = false; // the saved value names an entry of this set
    bool isDefault = false;    // the entry is the set's default, not asked for by name
    bool original = false;     // the entry is called Original
};

inline WeightsPick ResolveWeights(const Manifest& m, const std::string& chosen)
{
    WeightsPick pick;
    if (m.weights.empty())
        return pick;
    for (const auto& w : m.weights)
        if (!chosen.empty() && EqualsNoCase(w.first, chosen))
        {
            pick.name = w.first;
            pick.number = w.second;
            pick.chosenListed = true;
            pick.original = EqualsNoCase(w.first, "Original");
            return pick;
        }
    const std::pair<std::string, int>* fallback = &m.weights.front();
    for (const auto& w : m.weights)
        if (EqualsNoCase(w.first, "Original"))
            fallback = &w;
    pick.name = fallback->first;
    pick.number = fallback->second;
    pick.isDefault = true;
    pick.original = EqualsNoCase(fallback->first, "Original");
    return pick;
}

// The weights set number a [DlssNr] WeightsSetA value means in this set; `known` is false for an unknown non-empty one
// so the menu can say so.
inline int WeightsNumber(const Manifest& m, const std::string& chosen, bool* known = nullptr)
{
    const WeightsPick pick = ResolveWeights(m, chosen);
    if (known)
        *known = pick.chosenListed || chosen.empty();
    return pick.number;
}

// The name of the entry the combo shows as chosen ("" when the value is not one of them)
inline std::string WeightsListed(const Manifest& m, const std::string& chosen)
{
    for (const auto& w : m.weights)
        if (EqualsNoCase(w.first, chosen))
            return w.first;
    return {};
}

// The combo's first entry: the one that means "the set's default" (the empty value)
inline std::string WeightsDefaultLabel(const Manifest& m)
{
    const WeightsPick pick = ResolveWeights(m, std::string());
    if (pick.name.empty())
        return "The set's own";
    return pick.original ? "Original (the set's own)" : pick.name + " (this set's default)";
}

// What the combo shows for the saved value
inline std::string WeightsShown(const Manifest& m, const std::string& chosen)
{
    if (chosen.empty())
        return WeightsDefaultLabel(m);
    const std::string listed = WeightsListed(m, chosen);
    return listed.empty() ? chosen + " (not offered by this set)" : listed;
}

// 2xPass / 3xPass (and their variants, "2xPass Alt") hold two / three passes in one: 2 or 3, else 0
inline unsigned MultiPassOf(std::string_view name)
{
    if (name.size() >= 6 && EqualsNoCase(name.substr(1, 5), "xPass") && (name[0] == '2' || name[0] == '3'))
        return (unsigned) (name[0] - '0');
    return 0;
}

// The lines under the weights combo: the saved name is not in this set (and which weights run instead), and several
// passes on top of weights that already hold several
inline std::vector<std::string> WeightsLines(const Manifest& m, const std::string& chosen, unsigned passCount)
{
    std::vector<std::string> lines;
    const WeightsPick pick = ResolveWeights(m, chosen);
    if (pick.name.empty())
        return lines;
    if (!chosen.empty() && !pick.chosenListed)
        lines.push_back("The saved weights \"" + chosen + "\" are not in this set: " + pick.name + " runs instead.");
    if (MultiPassOf(pick.name) != 0 && passCount > 1)
        lines.push_back(pick.name + " already runs several passes in one: set Passes to 1.");
    return lines;
}

// The files a weights number needs: the untagged ones and the ones tagged with it. Only these are looked at and read
// for a weights name (the INT8 weights files are 300 MB each; a player runs one).
inline std::vector<File> NeededFiles(const Manifest& m, int weightsNumber)
{
    std::vector<File> needed;
    for (const File& f : m.files)
        if (f.weights.empty() || std::find(f.weights.begin(), f.weights.end(), weightsNumber) != f.weights.end())
            needed.push_back(f);
    return needed;
}

// The folder a set's files_from names, as the files look from outside (names and sizes only, no content read)
enum class FilesState
{
    Ok = 0,
    MissingFolder = 1, // the folder is not in the OptiScaler folder
    OtherVersion = 2   // it is there, but a needed file is missing or has another size
};

struct FilesProbe
{
    FilesState state = FilesState::Ok;
    std::string file; // the first needed file that is not as listed (OtherVersion)
};

// `osFolder` is the OptiScaler folder. A set with its own files (no files_from) is always Ok here: its files are
// checked by content when it is chosen.
inline FilesProbe ProbeFilesFrom(const std::filesystem::path& osFolder, const Manifest& m, int weightsNumber)
{
    FilesProbe probe;
    if (m.filesFrom.empty())
        return probe;
    std::error_code ec;
    const std::filesystem::path dir = osFolder / std::filesystem::path(m.filesFrom);
    if (!std::filesystem::is_directory(dir, ec))
    {
        probe.state = FilesState::MissingFolder;
        return probe;
    }
    for (const File& f : NeededFiles(m, weightsNumber))
    {
        std::error_code ec2;
        const auto size = std::filesystem::file_size(dir / std::filesystem::path(f.path).make_preferred(), ec2);
        if (ec2 || size != f.size)
        {
            probe.state = FilesState::OtherVersion;
            probe.file =
                f.path.substr(f.path.find_last_of('/') == std::string::npos ? 0 : f.path.find_last_of('/') + 1);
            return probe;
        }
    }
    return probe;
}

// Where a set's files, its plugin and the pack folder it hands the plugin are. A set with its own files keeps them in a
// folder named like its kind; one with files_from reads the folder of the OptiScaler folder (the NVFP4 pack is that
// folder itself, INT8 and FP8 keep theirs in a folder named like the kind inside it).
struct SetPaths
{
    std::filesystem::path filesRoot; // the files of the list are relative to this
    std::filesystem::path dll;       // the plugin, always in the set's own folder
    std::filesystem::path pack;
};

inline SetPaths PathsFor(const Manifest& m, const std::filesystem::path& setDir, const std::filesystem::path& osFolder)
{
    SetPaths p;
    const bool own = m.filesFrom.empty();
    p.filesRoot = own ? setDir : osFolder / std::filesystem::path(m.filesFrom);
    p.dll = setDir / m.dll;
    p.pack = (own || m.kind != Kind::Nvfp4) ? p.filesRoot / KindName(m.kind) : p.filesRoot;
    return p;
}

inline std::string HostRelease(const Manifest& m) { return "wilsjo2's OptiScaler NR " + m.filesVersion; }

// What the Kernels page says about a folder set whose folder is not right (empty when it is, or for a set with its own
// files)
inline std::string FilesFromLine(const Manifest& m, FilesState state)
{
    if (m.filesFrom.empty() || state == FilesState::Ok)
        return {};
    // His zip also holds OptiScaler.dll, OptiScaler.ini and libxess_fg.dll: unzipped over the game it would replace
    // this build, so the line says to copy the one folder only
    if (state == FilesState::MissingFolder)
        return "Needs " + HostRelease(m) + ": copy only its OptiScaler\\" + m.filesFrom +
               " folder into your OptiScaler folder";
    return "The " + m.filesFrom + " folder is another version: this set needs " + HostRelease(m) +
           " (copy only its OptiScaler\\" + m.filesFrom + " folder)";
}

// An INT8 set whose list has sm75 kernels runs on RTX 20 too (the host has no other engine for those cards)
inline bool HasRtx20Code(const Manifest& m)
{
    if (m.kind != Kind::Int8)
        return false;
    for (const auto& f : m.files)
        if (f.path.ends_with(".sm75.cubin"))
            return true;
    return false;
}

// Why the engine cannot run on this GPU, by its name and vendor ("RTX 20", "RTX 30", "RTX 40", "GTX", "a non-NVIDIA
// GPU"), or empty when it may. NVFP4 needs an RTX 50; INT8 and FP8 run on RTX 30, 40 and 50 (the lists name the code:
// sm86 for RTX 30, sm89 for RTX 40, where the shared helper file falls back to sm86, sm120 for RTX 50). A vendor id of
// 0 means unknown. A name this does not know is tried (workstation cards such as "RTX A4000" are Ampere). Turing cards
// named "Quadro RTX nnnn" and "TITAN RTX" are RTX 20, the mobile "RTX 2050" is Ampere (RTX 30), and "RTX 2000 Ada"
// style names are Ada (RTX 40).
// `rtx20` = the set carries RTX 20 code (HasRtx20Code), so a Turing card may run it.
inline std::string GpuRefusal(const std::string& adapterName, Kind kind = Kind::Nvfp4, unsigned vendorId = 0,
                              bool rtx20 = false)
{
    if (vendorId != 0 && vendorId != 0x10DE)
        return "a non-NVIDIA GPU";
    std::string n;
    for (char c : adapterName)
        n += (char) std::toupper((unsigned char) c);
    if (n.find("GTX") != std::string::npos)
        return "GTX";
    if (n.find("QUADRO RTX") != std::string::npos || n.find("TITAN RTX") != std::string::npos)
        return rtx20 ? std::string() : "RTX 20";
    size_t at = n.find("RTX ");
    if (at == std::string::npos)
        return {};
    at += 4;
    if (n.find(" ADA") != std::string::npos)
        return kind == Kind::Nvfp4 ? "RTX 40" : std::string();
    if (at + 4 <= n.size() && std::isdigit((unsigned char) n[at]) && std::isdigit((unsigned char) n[at + 1]) &&
        std::isdigit((unsigned char) n[at + 2]) && std::isdigit((unsigned char) n[at + 3]))
    {
        int family = (n[at] - '0') * 10 + (n[at + 1] - '0');
        if (family == 20 && n[at + 2] == '5' && n[at + 3] == '0')
            family = 30; // RTX 2050 (mobile) is an Ampere part
        if ((family == 20 && !rtx20) || (kind == Kind::Nvfp4 && (family == 30 || family == 40)))
            return "RTX " + std::to_string(family);
    }
    return {};
}

// The card reason of a set that can never run on this GPU, as the Kernels page says it (grey reason and status line)
inline std::string GpuLine(Kind kind, const std::string& refusal)
{
    return std::string(KindLabel(kind)) + " needs " + KindGpuNeed(kind) + " (this is " + refusal + ")";
}

// The plugin of a set was loaded: does it know its kind? `setKind` is its nr_engine_set_kind (null = the plugin has
// none: an NVFP4 plugin from before the kinds), `error` its last error text. Returns the reason in plain words, empty
// when the plugin can run this kind. Never reads the system's last error.
inline std::string CheckPluginKind(Kind kind, int (*setKind)(int), const char* (*error)(), const std::string& dllName)
{
    if (setKind == nullptr)
        return kind == Kind::Nvfp4
                   ? std::string()
                   : dllName + " is too old for " + KindLabel(kind) + ". Copy the nr_kernels folder again";
    if (setKind((int) kind) != 0)
        return {};
    const char* text = error ? error() : nullptr;
    return dllName +
           (text != nullptr && *text != 0 ? std::string(": ") + text : std::string(" cannot run ") + KindLabel(kind));
}

// The plugin of a set that names a host release must answer the same one: a list from one release with a plugin from
// another (a zip copied over an older pack by halves) is refused: the plugin is loaded to ask, then not used. `version`
// is its nr_engine_host_version (null = the plugin has none). Empty = fine, also for a set that names no release (the
// packs with their own files).
inline std::string CheckHostVersion(const std::string& wanted, const char* (*version)(), const std::string& dllName)
{
    if (wanted.empty())
        return {};
    const char* have = version ? version() : nullptr;
    if (have != nullptr && wanted == have)
        return {};
    return dllName + " is not the build this set was made for. Copy the nr_kernels folder again";
}

// What the engine plugin or the host says when a feature could not be made, in plain words (after "Base is running: ")
inline std::string ReasonText(const std::string& raw, Kind kind = Kind::Nvfp4)
{
    const std::string label = KindLabel(kind);
    auto has = [&](const char* text)
    {
        std::string low;
        for (char c : raw)
            low += (char) std::tolower((unsigned char) c);
        return low.find(text) != std::string::npos;
    };
    // The driver's own entry points missing is an old driver; an NVAPI call that failed is not (it could be anything),
    // and a decimal HRESULT 2147942414 is 0x8007000E, out of memory
    if (has("entry points") || has("cuda-on-d3d12"))
        return "the GPU driver is too old for " + label + ". Update the driver";
    if (has("memory") || has("e_outofmemory") || has("0x8007000e") || has("2147942414"))
        return "not enough free GPU memory for " + label;
    if (has("allocation limit"))
        return "too many different Model resolutions were tried for " + label;
    if (has("nvapi status"))
        return "the GPU driver refused an " + label + " call (" + std::string(Trim(raw.substr(0, 120))) + ")";
    if (has("no kernels") || has("sm_") || has("architecture"))
        return "this GPU has no " + label + " kernels";
    std::string text = raw;
    const std::string tail = " Nothing was shown.";
    const size_t cut = text.find(tail);
    if (cut != std::string::npos)
        text.erase(cut, tail.size());
    while (!text.empty() && (text.back() == ' ' || text.back() == '\n' || text.back() == '\r'))
        text.pop_back();
    return text.empty() ? label + " could not start" : text;
}

// Which model, if any, the engine runs for a pass. The one rule: the router, the surfaces, the per-region look and the
// page all ask it, none has a copy.
enum class Net
{
    None = 0, // the DLL's own kernels run the pass
    A = 1,    // the main network (Preset A)
    B = 2     // the small network (Preset B), from the files of an INT8 set that has them
};

struct PassFacts
{
    bool latched = false;     // the latched set is an engine set
    bool ready = false;       // its files were checked, the plugin is loaded, nothing failed
    bool modelBReady = false; // ... and its Model B files too, and the plugin can run them
    bool dllHasSmall = false; // the model DLL is known to have the small network (SmallModelIn)
};

// Preset A (1) is Model A. Preset B (2) is Model B whenever the set has it ready. Default (0) and the legacy 3 are the
// small network on a DLL that has one (what the DLL's own rule does), so the engine runs Model B for them only when the
// DLL is known to have it; otherwise the DLL's kernels run them as before.
inline Net ModelFor(const PassFacts& f, unsigned preset)
{
    if (!f.latched || !f.ready)
        return Net::None;
    if (preset == 1)
        return Net::A;
    if (!f.modelBReady)
        return Net::None;
    if (preset == 2)
        return Net::B;
    return f.dllHasSmall ? Net::B : Net::None;
}

// nvngx_dlssnr.dll 310.9.16 is the first with the small network (the weights card says the same: 310.9.16 is needed)
inline bool SmallModelIn(unsigned major, unsigned minor, unsigned patch)
{
    return major > 310u || (major == 310u && (minor > 9u || (minor == 9u && patch >= 16u)));
}

// Which passes the engine runs (ModelFor != None). Every other pass runs the DLL's own kernels through the forwarder.
inline bool PassUsesEngine(bool engineSetLatched, bool engineReady, unsigned preset, bool modelBReady = false,
                           bool dllHasSmall = false)
{
    return ModelFor({ engineSetLatched, engineReady, modelBReady, dllHasSmall }, preset) != Net::None;
}

// Does any of the first `passes` passes run on the engine (the surfaces are shared by every pass: they must be readable
// by the engine when one of them is on it, not only the first). presetOf(pass) is that pass's preset.
template <class PresetFn>
inline bool AnyPassUsesEngine(bool engineSetLatched, bool engineReady, unsigned passes, PresetFn presetOf,
                              bool modelBReady = false, bool dllHasSmall = false)
{
    for (unsigned pass = 0; pass < passes; ++pass)
        if (PassUsesEngine(engineSetLatched, engineReady, (unsigned) presetOf(pass), modelBReady, dllHasSmall))
            return true;
    return false;
}

// The presets of the first `passes` passes, in their order. One list for everything that asks what a frame's passes run
// on: the rebuild key, the look at the Preset B weights set and the wait for old weights to leave the GPU.
template <class PresetFn> inline std::vector<unsigned> PassPresets(unsigned passes, PresetFn presetOf)
{
    std::vector<unsigned> presets;
    for (unsigned pass = 0; pass < passes; ++pass)
        presets.push_back((unsigned) presetOf(pass));
    return presets;
}

inline std::string PresetName(unsigned preset)
{
    if (preset == 0)
        return "Default";
    if (preset == 1)
        return "Preset A";
    if (preset == 2)
        return "Preset B";
    return "Preset " + std::to_string(preset);
}

// One line per pass that does not run on the engine ("Pass 2 uses Preset B: the DLL's own kernels run for it"). The
// set is taken as ready here: the lines say what the set would not run.
// dllKnown: the model DLL's version is read once Neural Rendering starts; until then whether Default (and the old 3)
// run on the engine is not known, and no line says they do not.
inline std::vector<std::string> PassLines(const std::vector<unsigned>& presets, bool modelBReady = false,
                                          bool dllHasSmall = false, bool dllKnown = true)
{
    std::vector<std::string> lines;
    for (size_t i = 0; i < presets.size(); ++i)
        if (!PassUsesEngine(true, true, presets[i], modelBReady, dllHasSmall) &&
            !(modelBReady && !dllKnown && (presets[i] == 0 || presets[i] == 3)))
            lines.push_back("Pass " + std::to_string(i + 1) + " uses " + PresetName(presets[i]) +
                            ": the DLL's own kernels run for it");
    return lines;
}

// The grey line of the Kernels page under the set: which presets it runs (the same rule as ModelFor)
inline std::string PresetsLine(bool modelBReady, bool dllHasSmall, bool dllKnown = true)
{
    if (!modelBReady)
        return "Preset A runs this set; Preset B and Default run the DLL's own kernels.";
    if (!dllKnown)
        return "Preset A and Preset B run this set; Default is not known yet (it depends on the model DLL).";
    if (dllHasSmall)
        return "Preset A, Preset B and Default run this set.";
    return "Preset A and Preset B run this set; Default runs the DLL's own kernels.";
}

// What the page may say about Preset B for a set that is chosen but not (yet) running: a set that has Model B is taken
// to run it until a fault is known (files damaged, plugin too old, a create that failed), so no line says Preset B runs
// on the DLL while the files are still being checked or the set is not latched. The same answer for the pass lines and
// the grey line.
inline bool ModelBShown(bool manifestHasModelB, bool refused) { return manifestHasModelB && !refused; }

// The set has Model B files but they cannot be used (`file` is the first that is missing or damaged): Preset B stays on
// the DLL, Model A runs
inline std::string ModelBLine(const std::string& file)
{
    return "Preset B runs the DLL's own kernels: " + file + " is missing or damaged. Copy the nr_kernels folder again";
}

// The set's plugin does not have the Model B export (a copy from before it): not damage, and looking again does not
// help
inline std::string ModelBOldLine(const std::string& dll)
{
    return "Preset B runs the DLL's own kernels: " + dll +
           " is too old for it. Close the game and copy the nr_kernels folder again";
}

// A Model B create or evaluate failed: Model A goes on, Preset B stays on the DLL until the player tries again
inline std::string ModelBFailedLine(const std::string& reason)
{
    return "Preset B runs the DLL's own kernels: " + (reason.empty() ? std::string("Model B did not start") : reason);
}

// ---- [DlssNr] WeightsSetB on an INT8 set that has Model B
// A weights set (a folder in OptiScaler\nr_weights) can hold Model B's records for the INT8 engine beside its files for
// the DLL: a difference file (DlssNr_WeightsDiff.h) against the kernel set's own Model B records, and the records list.
// Both names carry the CRC32 of those own records, which set.txt lists: the right file is found without reading any.

inline std::string Hex8(uint32_t v)
{
    char text[9];
    snprintf(text, sizeof(text), "%08X", v);
    return text;
}

// extension: ".diff" or ".txt"
inline std::string Int8WeightsFile(uint32_t stockCrc, const char* extension)
{
    return std::string(WeightsRules::kResourceBInt8) + "." + Hex8(stockCrc) + extension;
}

// One of the set's own Model B files in its list (null = it lists none by that name)
inline const File* ListedB(const Manifest& m, const std::string& name)
{
    for (const File& f : m.filesB)
        if (EqualsNoCase(f.path, "modelB/" + name))
            return &f;
    return nullptr;
}

// What a weights set folder holds for these own records, from its file names
enum class Int8Files
{
    None,       // no INT8 file at all
    OtherStock, // difference files, all made for other records
    Incomplete, // the difference file or its list is missing
    Found
};

inline Int8Files FindInt8Files(const std::vector<std::string>& names, uint32_t stockCrc)
{
    bool any = false, diff = false, list = false;
    for (const std::string& name : names)
    {
        // Only a difference file says that: a .bin or another file under the same name is nothing the set can read
        WeightsRules::Models models;
        WeightsRules::NoteFile(models, name);
        any = any || models.b8;
        diff = diff || EqualsNoCase(name, Int8WeightsFile(stockCrc, ".diff"));
        list = list || EqualsNoCase(name, Int8WeightsFile(stockCrc, ".txt"));
    }
    if (diff && list)
        return Int8Files::Found;
    if (diff || list)
        return Int8Files::Incomplete;
    return any ? Int8Files::OtherStock : Int8Files::None;
}

// Is this records list one the plugin can run in place of the kernel set's own? The network is the same, so every
// launch line (name, offset, size) must be the same; only the blend weight is the weights set's own, and it must be
// there. A list that fails here would make the Model B create fail later, and Preset B would leave the engine.
inline bool RecordsListFits(std::string_view list, std::string_view own)
{
    struct Parsed
    {
        std::vector<std::string> launches; // their words, one space apart
        bool blend = false, bad = false;
    };
    const auto parse = [](std::string_view text)
    {
        Parsed p;
        while (!text.empty())
        {
            const size_t end = text.find('\n');
            std::string_view line = Trim(text.substr(0, end));
            text = end == std::string_view::npos ? std::string_view() : text.substr(end + 1);
            std::string words;
            while (!line.empty())
            {
                const size_t gap = line.find_first_of(" \t");
                if (!words.empty())
                    words += ' ';
                words += line.substr(0, gap);
                line = gap == std::string_view::npos ? std::string_view() : Trim(line.substr(gap));
            }
            if (words.rfind("launch ", 0) == 0)
                p.launches.push_back(std::move(words));
            else if (words.rfind("blendweight", 0) == 0)
            {
                unsigned long long value = 0;
                // float16 bits; the plugin takes the last line, so every one of them must be good
                if (words.rfind("blendweight ", 0) == 0 && ParseUnsigned(words.substr(12), value, 16) &&
                    value <= 0xFFFF)
                    p.blend = true;
                else
                    p.bad = true;
            }
        }
        return p;
    };
    const Parsed a = parse(list), b = parse(own);
    return a.blend && !a.bad && !a.launches.empty() && a.launches == b.launches;
}

// What became of the chosen Preset B weights set on the INT8 set. Decided by the check on the worker thread, not from
// how the folder looks. Every state but InUse runs the kernel set's own Model B records.
enum class WeightsBState
{
    Stock,         // none chosen
    InUse,         // the set's INT8 file runs
    Reading,       // there is a file for this set, and it is being read
    NoInt8File,    // the folder has none
    OtherStock,    // made for another version of the kernel set's records
    Damaged,       // the difference file or its list is damaged or missing
    NoNumber,      // no weights number of the plugin is free any more this session
    CannotUnpack,  // the unpacked records could not be made or written
    CannotOpen,    // they are there and good, but another program keeps them from being opened
    Linked,        // the folder they belong in is a link, or the cache is one that leads nowhere
    DamagedStays,  // damaged ones are there and are not deleted, because they or the cache are a link
    OwnUnreadable, // the kernel set's own Model B files could not be read, which the difference is against
    CannotStart    // the plugin could not start Model B with them
};

inline bool WeightsBWarns(WeightsBState s)
{
    return s != WeightsBState::Stock && s != WeightsBState::InUse && s != WeightsBState::Reading;
}

// Something the player can put right outside the game: a flip of the Neural Rendering switch, or picking the entry
// again, looks at the file again
inline bool WeightsBRetry(WeightsBState s) { return WeightsBWarns(s) && s != WeightsBState::NoNumber; }

// The one sentence about it, for the menu, the Status page and the log ("" = nothing to say)
inline std::string WeightsBLine(WeightsBState s, const std::string& kernelSet)
{
    const std::string notUsed = "Not used with " + kernelSet + ": ";
    const std::string own = " The kernel set's own weights run.";
    switch (s)
    {
    case WeightsBState::Stock:
        break;
    case WeightsBState::InUse:
        return "Runs on " + kernelSet + " with this set's INT8 file.";
    case WeightsBState::Reading:
        return "Reading the INT8 file...";
    case WeightsBState::NoInt8File:
        return notUsed + "this weights set has no INT8 file." + own;
    case WeightsBState::OtherStock:
        return notUsed + "its INT8 file was made for another version of the kernel set." + own;
    case WeightsBState::Damaged:
        return notUsed + "the INT8 file is damaged. Copy the weights set again, then pick it again." + own;
    case WeightsBState::NoNumber:
        return notUsed + "too many weights sets tried this session. Restart the game to use this one.";
    case WeightsBState::CannotUnpack:
        return notUsed +
               "the INT8 file could not be unpacked (not enough memory or disk space, or the folder is read-only)." +
               own;
    case WeightsBState::CannotOpen:
        return notUsed + "the unpacked INT8 file could not be opened (another program may be using it)." + own;
    case WeightsBState::Linked:
        return notUsed +
               "nr_kernels\\cache or this set's folder in it is a link. Replace the link with a real folder, then pick "
               "the set again." +
               own;
    case WeightsBState::DamagedStays:
        return notUsed +
               "a damaged unpacked file in nr_kernels\\cache was left there because of a link. Delete that file, then "
               "pick the set again." +
               own;
    case WeightsBState::OwnUnreadable:
        return notUsed + "the kernel set's own Model B files could not be read. Copy the nr_kernels folder again.";
    case WeightsBState::CannotStart:
        return notUsed + "Model B did not start with the INT8 file." + own;
    }
    return {};
}

// The same in a few words, for the Status page's Model row ("" = in use, or nothing to say)
inline const char* WeightsBShort(WeightsBState s)
{
    switch (s)
    {
    case WeightsBState::NoInt8File:
        return "no INT8 file";
    case WeightsBState::OtherStock:
        return "INT8 file for another kernel set";
    case WeightsBState::Damaged:
        return "INT8 file damaged";
    case WeightsBState::NoNumber:
        return "too many sets tried";
    case WeightsBState::CannotUnpack:
        return "cannot unpack";
    case WeightsBState::CannotOpen:
        return "cannot open the INT8 file";
    case WeightsBState::Linked:
        return "cache folder is a link";
    case WeightsBState::DamagedStays:
        return "damaged file in the cache";
    case WeightsBState::OwnUnreadable:
        return "kernel set unreadable";
    case WeightsBState::CannotStart:
        return "Model B did not start";
    default:
        return "";
    }
}

// The weights numbers (1 to 7) Model B's records run under, for the session. The router's wait for old weights to leave
// the GPU knows them by number only, so two different records never share one. The kernel set's own records keep the
// number of its set.txt; every other set gets a free one and keeps it.
class WeightsBNumbers
{
  public:
    // `scope`: the kernel set (each has its own plugin, so its own numbers). `records`: what tells the records apart.
    // Would Assign find a number? Asked before the records are unpacked: a number is only spent on good ones.
    bool HasRoom(const std::string& scope, int stockNumber, const std::string& records) const
    {
        WeightsBNumbers copy = *this;
        return copy.Assign(scope, stockNumber, records) != 0;
    }
    // `preferred`: taken when it is free. 0 = none is free.
    int Assign(const std::string& scope, int stockNumber, const std::string& records, int preferred = 0)
    {
        std::map<int, std::string>& used = _used[scope + "|" + std::to_string(stockNumber)];
        for (const auto& u : used)
            if (u.second == records)
                return u.first;
        const auto free = [&](int n) { return n >= 1 && n <= kMax && n != stockNumber && used.count(n) == 0; };
        int number = free(preferred) ? preferred : 0;
        for (int n = 1; n <= kMax && number == 0; ++n)
            if (free(n))
                number = n;
        if (number != 0)
            used[number] = records;
        return number;
    }
    static constexpr int kMax = 7;

  private:
    std::map<std::string, std::map<int, std::string>> _used;
};

// ---- Who runs the passes on Preset B and Default, and what the menu and the Status page say about the weights set

struct ModelBFacts
{
    bool usable = false;   // the latched set runs Model B, or will when its check ends
    bool dllSmall = false; // Default is Model B too
    WeightsBState state = WeightsBState::Stock;
    std::string kernelSet;
};

// A latched set that lists Model B may still not run it: a refused card or folder, a damaged file, an old plugin, a
// failed create. Preset B is on the DLL then, and the DLL's file is the one that counts.
inline bool ModelBUsable(bool listsModelB, bool refused, bool checking, bool ready)
{
    return listsModelB && !refused && (checking || ready);
}

// Does any of these passes run on the engine's Model B once it is ready?
inline bool AnyPassWantsModelB(const std::vector<unsigned>& presets, bool dllSmall)
{
    for (const unsigned preset : presets)
        if (ModelFor({ true, true, true, dllSmall }, preset) == Net::B)
            return true;
    return false;
}

struct ModelBUse
{
    bool onEngine = false; // the engine set's Model B: its own weights, or the weights set's INT8 file
    bool onDll = false;    // the weights set's file for the DLL
    std::string line;      // about the engine's passes ("" = nothing to say)
    bool warns = false;    // amber, not grey
    std::string notInUse;  // the few words for the Model row
};

inline ModelBUse UseOfModelB(const std::vector<unsigned>& presets, const ModelBFacts& f)
{
    ModelBUse use;
    for (const unsigned preset : presets)
    {
        if (preset == 1)
            continue;
        (ModelFor({ true, true, f.usable, f.dllSmall }, preset) == Net::B ? use.onEngine : use.onDll) = true;
    }
    if (use.onEngine)
    {
        use.line = WeightsBLine(f.state, f.kernelSet);
        use.warns = WeightsBWarns(f.state);
        if (!use.onDll)
            use.notInUse = WeightsBShort(f.state);
    }
    return use;
}

// What stands behind a weights set's name in the Preset B list. `state`: what the check found, for the chosen entry
// (Stock for the others and before a check): it wins over the file names, so the entry and the line under the list
// never disagree.
inline const char* WeightsBSuffix(const WeightsRules::Models& files, bool engineRunsModelB, WeightsBState state)
{
    if (!engineRunsModelB)
        return !files.b ? " (no file for this model)" : "";
    const bool noFile = state == WeightsBState::Stock ? !files.b8 : state == WeightsBState::NoInt8File;
    return noFile ? " (no INT8 file)" : "";
}

// The menu's line about the forwarder ("both models run the DLL's own weights") is about passes on the DLL. False when
// every pass that uses a chosen set runs on the engine, which never asks the forwarder.
inline bool ForwarderLineCounts(const std::vector<unsigned>& presets, bool chosenA, bool chosenB, bool engineRunsA,
                                const ModelBFacts& f)
{
    bool onEngine = false;
    for (const unsigned preset : presets)
    {
        if (!(preset == 1 ? chosenA : chosenB))
            continue;
        const bool engine =
            preset == 1 ? engineRunsA : ModelFor({ true, true, f.usable, f.dllSmall }, preset) == Net::B;
        if (!engine)
            return true;
        onEngine = true;
    }
    return !onEngine;
}

// Reuse bottleneck, per evaluation, for an engine feature: what the plugin is asked (nr_engine_set_reuse)
enum class ReuseMode
{
    Off = 0,   // compute, keep nothing (VitEvery = 1, or a frame that must be a full one)
    Reuse = 1, // skip the ViT run, restore the kept result
    Save = 2   // compute and keep the result for the next evaluation
};

// `every` is [DlssNr] VitEvery (1 or 2), `slot` the frame number shared by every pass of a frame (the same cadence as
// the DLL's own Reuse bottleneck: a pass computes when slot % every == 0), `forcedFull` a frame that must compute and
// keep nothing (Reuse detail or the edit cache runs), `saveUsable` the last saved result was recorded on a list that
// was submitted (or is still pending), and `skipsInARow` how many evaluations in a row reused already. A reset frame
// always computes and saves; the plugin repeats these checks itself.
inline ReuseMode ChooseReuse(unsigned every, long long slot, bool reset, bool forcedFull, bool saveUsable,
                             unsigned skipsInARow)
{
    if (every < 1)
        every = 1;
    if (every > 2)
        every = 2;
    if (forcedFull || every <= 1)
        return ReuseMode::Off;
    const bool due = slot >= 0 && slot % every == 0;
    if (reset || due || !saveUsable || skipsInARow + 1 >= every)
        return ReuseMode::Save;
    return ReuseMode::Reuse;
}

// Where a saved result stands: the list it was recorded on is pending, was submitted, or was discarded (reset without
// being executed) -- a discarded one is never restored
enum class SaveState
{
    None = 0,
    Pending = 1,
    Done = 2,
    Discarded = 3
};
inline bool SaveUsable(SaveState s) { return s == SaveState::Pending || s == SaveState::Done; }

// CRC32 over a block, continuing from `crc` (start with 0xFFFFFFFF, finish with ^ 0xFFFFFFFF). Slicing by eight: the
// packs are hundreds of MB and are checked once per set and session.
inline uint32_t Crc32Update(uint32_t crc, const uint8_t* data, size_t size)
{
    static const auto table = []
    {
        std::array<std::array<uint32_t, 256>, 8> t {};
        for (uint32_t i = 0; i < 256; ++i)
        {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k)
                c = (c & 1u) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            t[0][i] = c;
        }
        for (uint32_t i = 0; i < 256; ++i)
            for (int s = 1; s < 8; ++s)
                t[s][i] = (t[s - 1][i] >> 8) ^ t[0][t[s - 1][i] & 0xFFu];
        return t;
    }();
    while (size >= 8)
    {
        const uint32_t a =
            (uint32_t) data[0] | (uint32_t) data[1] << 8 | (uint32_t) data[2] << 16 | (uint32_t) data[3] << 24;
        const uint32_t b =
            (uint32_t) data[4] | (uint32_t) data[5] << 8 | (uint32_t) data[6] << 16 | (uint32_t) data[7] << 24;
        const uint32_t x = a ^ crc;
        crc = table[7][x & 0xFFu] ^ table[6][(x >> 8) & 0xFFu] ^ table[5][(x >> 16) & 0xFFu] ^ table[4][x >> 24] ^
              table[3][b & 0xFFu] ^ table[2][(b >> 8) & 0xFFu] ^ table[1][(b >> 16) & 0xFFu] ^ table[0][b >> 24];
        data += 8;
        size -= 8;
    }
    while (size--)
        crc = table[0][(crc ^ *data++) & 0xFFu] ^ (crc >> 8);
    return crc;
}

// Reads a file once and checks its size and CRC32 against the manifest. Returns false when it does not match. `done`,
// when given, grows by the bytes read (the menu shows MB checked of MB in all).
inline bool CheckFile(const std::filesystem::path& file, const File& entry, std::atomic<bool>& cancel,
                      std::atomic<unsigned long long>* done = nullptr)
{
    std::error_code ec;
    if (std::filesystem::file_size(file, ec) != entry.size || ec)
        return false;
    std::ifstream in(file, std::ios::binary);
    if (!in)
        return false;
    std::vector<uint8_t> buffer(1u << 20);
    uint32_t crc = 0xFFFFFFFFu;
    while (in && !cancel)
    {
        in.read(reinterpret_cast<char*>(buffer.data()), (std::streamsize) buffer.size());
        const auto got = (size_t) in.gcount();
        if (got == 0)
            break;
        crc = Crc32Update(crc, buffer.data(), got);
        if (done)
            done->fetch_add(got);
    }
    return !cancel && (crc ^ 0xFFFFFFFFu) == entry.crc;
}

// A path as UTF-8 text for stamps and log lines. path::string() throws for a folder name outside the system code page,
// and these run on the render thread and on the check's worker thread.
inline std::string PathText(const std::filesystem::path& p)
{
    try
    {
        const auto u8 = p.generic_u8string();
        return std::string(u8.begin(), u8.end());
    }
    catch (...)
    {
        return "(a folder whose name cannot be written out)";
    }
}

// A set that was checked this session is not read again at every switch: what identifies it is the folder, the
// manifest's text and every listed file's size and write time. Any difference, or a file that cannot be looked at,
// gives no stamp (empty) and the whole set is read.
// `files` are the ones the chosen weights name needs; `tag` tells weights names apart (the same folder and manifest,
// other files).
inline std::string FolderStamp(const std::filesystem::path& dir, const std::vector<File>& files,
                               const std::string& manifestText, const std::string& tag = std::string())
{
    uint32_t crc = 0xFFFFFFFFu;
    crc = Crc32Update(crc, reinterpret_cast<const uint8_t*>(manifestText.data()), manifestText.size()) ^ 0xFFFFFFFFu;
    std::string stamp = PathText(dir) + "|" + std::to_string(crc) + "|" + tag;
    for (const File& f : files)
    {
        std::error_code ec;
        const auto path = dir / std::filesystem::path(f.path).make_preferred();
        const auto size = std::filesystem::file_size(path, ec);
        if (ec || size != f.size)
            return {};
        const auto time = std::filesystem::last_write_time(path, ec);
        if (ec)
            return {};
        stamp += "|" + std::to_string((long long) time.time_since_epoch().count());
    }
    return stamp;
}

inline std::string FolderStamp(const std::filesystem::path& dir, const Manifest& m, const std::string& manifestText)
{
    return FolderStamp(dir, m.files, manifestText);
}

class VerifiedSets
{
  public:
    bool Has(const std::string& stamp)
    {
        std::lock_guard<std::mutex> lock(_m);
        return !stamp.empty() && _stamps.count(stamp) != 0;
    }
    void Add(const std::string& stamp)
    {
        if (stamp.empty())
            return;
        std::lock_guard<std::mutex> lock(_m);
        _stamps.insert(stamp);
    }
    void Clear()
    {
        std::lock_guard<std::mutex> lock(_m);
        _stamps.clear();
    }

  private:
    std::mutex _m;
    std::set<std::string> _stamps;
};

// What the page shows for an engine set. The generic lines (not DirectX 12, Neural Rendering off, set changed while on)
// are KernelSetRules::StatusFor's.
struct EngineInput
{
    Kind kind = Kind::Nvfp4;
    std::string dllName = "nr_engine.dll"; // the set's plugin, for "is missing or would not load"
    std::string name;                      // the latched set, "NVFP4 (RTX 50)"
    bool manifestOk = true;
    bool manifestNewer = false; // the manifest asks for something only a newer OptiScaler runs
    std::string gpuName;        // the adapter, for "Active: ... on RTX 5070 Ti"
    std::string gpuRefusal;     // GpuRefusal(adapter)
    bool checking = false;      // the files are being read
    unsigned long long checkedBytes = 0;
    unsigned long long totalBytes = 0;
    std::string damagedFile;  // the first file that does not match the manifest
    std::string filesFrom;    // the set's files_from folder ("" = its own files)
    std::string filesVersion; // the release the set's files come from
    std::string filesRefusal; // FilesFromLine: the folder is missing or another version ("" = fine)
    bool dllFailed = false;   // the plugin is missing or would not load
    std::string dllReason;    // why, when the plugin said (too old for the kind, ...); empty = the generic words
    std::string createReason; // the plugin's reason when the last create failed
    bool failedEarlier = false;
    bool featureBuilt = false;
    bool engineRunning = false;  // the last create of an engine pass came back
    bool anyPassOnEngine = true; // at least one pass is on the engine (ModelFor)
    bool hasModelB = false;      // the set's manifest lists Model B
    bool modelBReady = false;    // the set has Model B and it can run (the "no pass" line then says "on this set")
    std::string modelBFile;      // the first Model B file that is missing or damaged ("" = none; ModelBLine)
    bool modelBOld = false;      // the plugin has no Model B export (ModelBOldLine)
    bool modelBDidFail = false; // a Model B create or evaluate failed (a flag of its own: the reason text may be empty)
    std::string modelBFailed;   // the reason it failed (ModelBFailedLine)
    // Model B is known not to run on this set (the page says Preset B uses the DLL); false while it is only unchecked
    bool ModelBRefused() const { return !modelBFile.empty() || modelBOld || modelBDidFail; }
};

// The Reuse bottleneck line of the page for the kind of the set
inline std::string ReuseLine(Kind kind)
{
    if (KindHasReuse(kind))
        return "Reuse bottleneck: follows Performance > Reuse (every 2nd frame at most), with this set too.";
    return std::string("Reuse bottleneck: not available with ") + KindLabel(kind) +
           " (every frame runs the whole model).";
}

struct EngineStatus
{
    std::string text;
    int severity = 0; // 0 normal, 1 good, 2 warning, 3 error (the same order as KernelSetRules::Severity)
    bool retry = false;
};

inline EngineStatus StatusFor(const EngineInput& in)
{
    if (!in.manifestOk)
    {
        if (in.manifestNewer)
            return { "Base is running: this set needs a newer OptiScaler", 2, false };
        return { "Base is running: the set's files are damaged. Copy the nr_kernels folder again", 2, true };
    }
    if (!in.gpuRefusal.empty())
        return { "Base is running: " + GpuLine(in.kind, in.gpuRefusal), 2, false };
    if (!in.filesRefusal.empty())
        return { in.filesRefusal + ". Base is running.", 2, true };
    if (in.checking)
        return { "Checking files: " + std::to_string(in.checkedBytes >> 20) + " of " +
                     std::to_string((in.totalBytes + (1u << 20) - 1) >> 20) + " MB",
                 0, false };
    if (!in.damagedFile.empty() && !in.filesFrom.empty())
        return { "Base is running: " + in.damagedFile +
                     " is not the one this set expects (another version, or damaged). Put the " + in.filesFrom +
                     " folder from wilsjo2's OptiScaler NR " + in.filesVersion + " there again (copy only that folder)",
                 2, true };
    if (!in.damagedFile.empty())
        return { "Base is running: " + in.damagedFile + " is damaged. Copy the nr_kernels folder again", 2, true };
    if (in.dllFailed && !in.dllReason.empty())
        return { "Base is running: " + in.dllReason, 2, true };
    if (in.dllFailed)
        return { "Base is running: " + in.dllName + " is missing or would not load. Copy the nr_kernels folder again",
                 2, true };
    // A create that failed is not tried again until the player asks (the status keeps the reason; an unreadable one
    // falls back to the generic words)
    if (in.failedEarlier)
        return { in.createReason.empty()
                     ? std::string("Base is running: ") + KindLabel(in.kind) + " did not start properly last time."
                     : "Base is running: " + ReasonText(in.createReason, in.kind),
                 2, true };
    if (in.featureBuilt && !in.anyPassOnEngine)
    {
        // Every pass is on Preset B or Default, and Model B has a fault: Try again is the one thing that can help
        if (!in.modelBFile.empty() || in.modelBDidFail)
            return { std::string("No pass runs on this set: its Model B ") +
                         (!in.modelBFile.empty() ? "files are missing or damaged" : "stopped") +
                         ", so Preset B uses the DLL's own kernels. Try again",
                     2, true };
        return { std::string(in.modelBReady ? "No pass runs on this set: " : "No pass runs Preset A: ") +
                     KindLabel(in.kind) + " is not used",
                 2, false };
    }
    if (!in.featureBuilt || !in.engineRunning)
        return { "Restarting Neural Rendering", 0, false };
    // Active, but Model B's files are damaged or its create failed: Try again is still offered (the status stays good)
    const bool tryAgain = !in.modelBFile.empty() || in.modelBDidFail;
    return { "Active: " + in.name + (in.gpuName.empty() ? std::string() : " on " + in.gpuName), 1, tryAgain };
}
} // namespace DlssNr::EngineRules
