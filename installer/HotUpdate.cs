using System;
using System.Collections.Generic;
using System.IO;
using System.IO.Compression;
using System.Linq;
using System.Text.RegularExpressions;

namespace RadeonInstaller
{
    // ZIPs are local, user-selected releases. Hashes check consistency, not publisher identity.
    static class HotUpdate
    {
        const string Core = "part_manifest.json";
        const string Exe = "2RadeonNR-Installer.exe";
        static string Info(int n) { return "base_info_part" + n + ".json"; }
        internal sealed class Inventory
        {
            public int SchemaVersion { get; set; }
            public int Part { get; set; }
            public int AppVersionCode { get; set; }
            public string AppVersion { get; set; }
            public Dictionary<string,string> MinBaseVersion { get; set; }
            public Dictionary<string,Dictionary<string,string>> Parts { get; set; }
        }
        internal sealed class BaseInfo
        {
            public int Part { get; set; }
            public string BaseVersion { get; set; }
        }
        static void Require(bool ok, string reason)
        {
            if (!ok) throw new IOException(reason);
        }
        static string Clean(string name)
        {
            name = name.Replace('/', '\\');
            foreach (string s in name.Split('\\'))
                Require(s.Length > 0 && s != "." && !s.EndsWith(".") && !s.EndsWith(" ") &&
                    s.IndexOfAny(Path.GetInvalidFileNameChars()) < 0 && !s.Contains("~") &&
                    !Regex.IsMatch(s, @"^(CON|PRN|AUX|NUL|COM\d|LPT\d)(\.|$)",RegexOptions.IgnoreCase),
                    "压缩包路径无效：" + name);
            return name;
        }
        static bool Managed(string name)
        {
            return name.StartsWith(@"payload\",StringComparison.OrdinalIgnoreCase) ||
                name.StartsWith(@"Licenses\",StringComparison.OrdinalIgnoreCase) ||
                name.StartsWith(@"Sources\",StringComparison.OrdinalIgnoreCase) ||
                new[] { Exe, Exe+".config", Core, Info(1), Info(2), Info(3), "payload.json",
                        "使用帮助.txt", "来源目录说明.md", "目录说明.md" }.Contains(name,StringComparer.OrdinalIgnoreCase);
        }
        // Only verified bytes receive their final filenames, during commit.
        static string Pending(string stage,string key) { return Paths.Under(stage,key+".partial"); }

        static T RetryFile<T>(Func<T> operation, string path)
        {
            for (int attempt=1;;attempt++)
            {
                try { return operation(); }
                catch (Exception e) when (e is IOException || e is UnauthorizedAccessException)
                {
                    int code=e.HResult & 65535;
                    if (code!=5 && code!=32 && code!=33) throw;
                    if (attempt==5)
                        throw new IOException("访问文件失败（错误 "+code+"，已尝试 5 次）："+path+
                            "\n请检查文件占用、目录权限及安全软件拦截记录。",e);
                    System.Threading.Thread.Sleep(300*attempt);
                }
            }
        }

        static void MoveFile(string source,string target)
        {
            RetryFile(() => { File.Move(Paths.Long(source),Paths.Long(target)); return true; },target);
        }

        sealed class Reader
        {
            public long Remaining = 6L << 30;
            public int Count;
            public readonly HashSet<string> Seen = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
            public readonly HashSet<int> Selected = new HashSet<int>();
            public bool Full;
            public void Read(string file, string stage, bool inner)
            {
                using (var zip = ZipFile.OpenRead(file))
                {
                    var entries = zip.Entries.Where(e => e.Name.Length != 0).ToArray();
                    Require(entries.Length > 0 && (Count += entries.Length) <= 25000, "压缩包为空或文件过多。");
                    var names = entries.Select(e => Clean(e.FullName)).ToArray();
                    string prefix = names[0].Split('\\')[0] + "\\";
                    if (names.All(n => n.StartsWith(prefix,StringComparison.Ordinal)))
                        names = names.Select(n => n.Substring(prefix.Length)).ToArray();
                    if (names.Any(n => n.EndsWith(".zip",StringComparison.OrdinalIgnoreCase) && !n.Contains("\\")))
                    {
                        Require(!inner && !Full && Selected.Count == 0, "请单独选择一个完整包。");
                        Full = true;
                        for (int i=0;i<entries.Length;i++)
                        {
                            if (names[i] == "2RadeonNR-OneClick-Extract.cmd" || names[i] == "SHA256SUMS.txt") continue;
                            Require(!names[i].Contains("\\") && names[i].EndsWith(".zip",StringComparison.OrdinalIgnoreCase), "完整包包含未知文件。");
                            string temp = Path.Combine(stage,Guid.NewGuid().ToString("N")+".zip");
                            Extract(entries[i], temp);
                            try { Read(temp,stage,true); } finally { File.Delete(temp); }
                        }
                        Require(Selected.Count == 4,"完整包缺少分包。");
                        return;
                    }
                    var ids = Enumerable.Range(0,4).Where(n => names.Contains(n==0 ? Core : Info(n))).ToArray();
                    if (ids.Length == 4 && !inner && Selected.Count == 0) Full=true;
                    else Require(ids.Length == 1 && (!Full || inner), "请选择编号分包或新版完整 ZIP。");
                    foreach (int n in ids) Require(Selected.Add(n),"同一编号只能选择一个版本。");
                    for (int i=0;i<entries.Length;i++)
                    {
                        string key = names[i];
                        Require(Managed(key) && Seen.Add(key), "未知或重复文件：" + key);
                        Extract(entries[i], Pending(stage,key));
                    }
                }
            }
            void Extract(ZipArchiveEntry entry, string path)
            {
                Require(entry.Length <= Remaining, "解压数据过大。");
                Directory.CreateDirectory(Paths.Long(Path.GetDirectoryName(path)));
                using (var src=entry.Open())
                using (var dst=RetryFile(() => new FileStream(Paths.Long(path),FileMode.CreateNew,FileAccess.Write),path))
                {
                    byte[] buffer = new byte[81920];
                    int read;
                    while ((read=src.Read(buffer,0,buffer.Length))>0)
                    {
                        Require((Remaining-=read)>=0 && dst.Length+read<=entry.Length,"压缩包长度异常。");
                        dst.Write(buffer,0,read);
                    }
                    Require(dst.Length==entry.Length,"压缩包不完整。");
                }
            }
        }
        static Version Number(string v)
        {
            Version result;
            Require(Version.TryParse(v.Contains(".") ? v : v+".0",out result),"底包版本格式不正确。");
            return result;
        }
        static HashSet<string> Validate(string root,string stage,Reader reader,out string version)
        {
            bool core=reader.Selected.Contains(0);
            var manifest=Json.Read<Inventory>(core ? Pending(stage,Core) : Paths.Under(root,Core));
            Require(manifest.SchemaVersion==2 && manifest.Part==0 && manifest.Parts!=null &&
                    manifest.AppVersionCode>0 && !string.IsNullOrWhiteSpace(manifest.AppVersion),
                    "此分包不支持热更新，请使用新版完整包。");
            version=manifest.AppVersion;
            if (!reader.Full && core)
            {
                var local=Json.Read<Inventory>(Paths.Under(root,Core));
                Require(local.SchemaVersion==2 && local.AppVersionCode>0 && manifest.AppVersionCode>=local.AppVersionCode,
                    "本地核心版本不兼容或分包过旧，请选择完整包。");
            }
            var expected=new HashSet<string>(StringComparer.OrdinalIgnoreCase);
            var all=new HashSet<string>(StringComparer.OrdinalIgnoreCase);
            if (core) expected.Add(Core);
            int routes=0;
            for(int n=0;n<=3;n++)
            {
                bool supplied=reader.Selected.Contains(n);
                Func<string,string> resolve = name => supplied ? Pending(stage,name) : Paths.Under(root,name);
                if(n>0)
                {
                    string marker=resolve(Info(n));
                    if(n>=2 && !supplied && !File.Exists(marker)) continue;
                    Require(File.Exists(marker),"缺少 "+n+" 号底包，请补选或使用完整包。");
                    var info=Json.Read<BaseInfo>(marker);
                    Require(info.Part==n && Number(info.BaseVersion)>=Number(manifest.MinBaseVersion[n.ToString()]),
                        n+" 号底包过旧或编号不符，请补选对应底包。");
                    if(n>=2) routes++;
                }
                var files=manifest.Parts[n.ToString()];
                Require(files.ContainsKey(n==0 ? Exe : Info(n)), "分包清单不完整。");
                foreach(var item in files)
                {
                    string name=Clean(item.Key);
                    Require(Managed(name) && all.Add(name),"分包清单冲突："+name);
                    if(supplied) expected.Add(name);
                    string path=resolve(name);
                    Require(File.Exists(Paths.Long(path)) && Paths.Same(Paths.Hash(path),item.Value),
                        n+" 号包内容不匹配，请补选匹配的分包或完整包。\n"+name);
                }
            }
            Require(routes>0 && all.Contains("payload.json") && all.Contains(Exe+".config"),"缺少路线底包或程序清单。");
            Require(expected.SetEquals(reader.Seen),"分包存在清单外文件或缺少文件。");
            return expected;
        }
        internal static string Apply(string root,string[] archives)
        {
            Require(archives.Length>=1 && archives.Length<=4,"请选择完整包或 1 至 4 个编号 ZIP。");
            string id=Guid.NewGuid().ToString("N");
            string stage=Paths.Under(root,".update-"+id);
            Directory.CreateDirectory(stage);
            try
            {
                var reader=new Reader();
                foreach(string archive in archives) reader.Read(archive,stage,false);
                string version;
                var files=Validate(root,stage,reader,out version);
                string backup=Paths.Under(root,"热更新备份-"+DateTime.Now.ToString("yyyyMMdd-HHmmss")+"-"+id.Substring(0,6));
                var moved=new List<string>();
                var installed=new List<string>();
                try
                {
                    // Rename the running image last. Windows keeps its old mapping until exit.
                    foreach(string key in files.OrderBy(k=>Paths.Same(k,Exe) ? 1 : 0))
                    {
                        string dst=Paths.Under(root,key), src=Pending(stage,key);
                        if(File.Exists(Paths.Long(dst)))
                        {
                            string old=Paths.Under(backup,key);
                            Directory.CreateDirectory(Paths.Long(Path.GetDirectoryName(old)));
                            MoveFile(dst,old);
                            moved.Add(key);
                        }
                        Directory.CreateDirectory(Paths.Long(Path.GetDirectoryName(dst)));
                        MoveFile(src,dst);
                        installed.Add(key);
                    }
                }
                catch(Exception error)
                {
                    var failed=new List<string>();
                    installed.Reverse();
                    foreach(string key in installed)
                        try { MoveFile(Paths.Under(root,key),Pending(stage,key)); } catch { failed.Add(key); }
                    moved.Reverse();
                    foreach(string key in moved)
                        try { MoveFile(Paths.Under(backup,key),Paths.Under(root,key)); }
                        catch { failed.Add(key); }
                    throw new IOException(failed.Count==0 ? "更新未完成，已回退。\n"+error.Message :
                        "回退不完整，请从以下目录恢复："+backup+"\n"+string.Join(", ",failed.Take(3)),error);
                }
                return "已更新至 "+version+"。游戏目录未改动，请对目标游戏重新安装。"+
                    (moved.Count==0 ? "" : "\n原文件备份："+backup);
            }
            finally { try { Directory.Delete(stage,true); } catch(IOException) {} catch(UnauthorizedAccessException) {} }
        }
    }
}
