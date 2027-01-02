// Included inside cfx::profile. Only read records for the current executable.
static uint32_t DatabaseCRC(const std::string& bytes)
{
    static const auto table = [] {
        std::vector<uint32_t> t(256);
        for (unsigned i=0; i<256; ++i) {
            unsigned v=i;
            for (int k=0; k<8; ++k) v=(v>>1)^((v&1)?0xedb88320u:0u);
            t[i]=v;
        }
        return t;
    }();
    uint32_t crc=~0u;
    for (unsigned char c:bytes) crc=(crc>>8)^table[(crc^c)&255];
    return ~crc;
}

static bool ReadDatabase(const fs::path& file, std::vector<Profile>& out)
{
    std::ifstream in(file,std::ios::binary);
    char magic[8];
    uint32_t len,crc;
    if (!in.read(magic,8) || memcmp(magic,"CFPAK001",8) ||
        !in.read(reinterpret_cast<char*>(&len),4) || len>1048576 ||
        !in.read(reinterpret_cast<char*>(&crc),4)) return false;
    std::string raw(len,0);
    json::Value rows;
    if (!in.read(raw.data(),len) || DatabaseCRC(raw)!=crc ||
        !json::Value::Parse(raw,&rows) || !rows.IsArray()) return false;
    const auto exe=Lower(CurrentExeName());
    std::vector<Profile> pending;
    for (size_t i=0;i<rows.Size();++i) {
        const auto& row=rows.At(i);
        bool match=false;
        for (const auto& name:StringArray(row.Get("exe"))) match |= Lower(name)==exe;
        if (!match) continue;
        auto id=row.GetString("id","");
        if (id.empty() || id.size()>96 || id.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_-")!=std::string::npos) return false;
        if (std::any_of(out.begin(),out.end(),[&](const Profile& p){return p.id==id;})) continue;
        int offset=row.GetInt("offset",-1), size=row.GetInt("size",-1);
        if (offset<0 || offset>(1<<30) || size<8 || size>(64<<20)) return false;
        std::string data(size,0);
        if (!in.seekg(16+len+offset) || !in.read(data.data(),size) ||
            std::to_string(DatabaseCRC(data))!=row.GetString("crc","")) return false;
        size_t pos=0;
        auto next=[&] {
            uint32_t n;
            memcpy(&n,data.data()+pos,4);
            pos+=4;
            return n;
        };
        auto n=next(), count=next();
        Profile p;
        if (n>data.size()-pos || !count || count>4096 ||
            !ProfileFromJsonText(data.substr(pos,n),&p,nullptr) || p.id!=id) return false;
        pos+=n;
        auto assets=std::make_shared<PackedAssets>();
        while (count--) {
            if (data.size()-pos<8) return false;
            auto k=next(), b=next();
            if (k<13 || k>240 || k>data.size()-pos) return false;
            auto key=data.substr(pos,k);
            pos+=k;
            if (key.compare(0,8,"shaders/") || key.substr(k-4)!=".cso" ||
                b<32 || b>(16<<20) || b>data.size()-pos || data.compare(pos,4,"DXBC") ||
                !assets->emplace(key,std::vector<uint8_t>(data.begin()+pos,data.begin()+pos+b)).second) return false;
            pos+=b;
        }
        if (pos!=data.size()) return false;
        for (auto& s:p.shaders) if (s.enabled && !assets->count(s.replacementFile)) return false;
        p.dir=(file.parent_path()/"Settings"/id).u8string();
        p.packed=std::move(assets);
        p.databaseRevision=row.GetString("crc","");
        p.validationLevel=row.GetInt("level",0);
        if(p.status=="pilot" && !p.IsPilot()) return false;
        pending.push_back(std::move(p));
    }
    for (auto& p:pending) out.push_back(std::move(p));
    return true;
}
