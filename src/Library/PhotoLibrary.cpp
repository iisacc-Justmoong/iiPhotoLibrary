#include "PhotoLibrary.h"
#include <algorithm>
#include <cctype>

namespace iiPhotoLibrary {
/// Keep the original extension when bounding the UTF-8 name. Never cut a
/// multi-byte code point or allow path separators to become directory entries.
std::string importedResourceName(const std::string& id,int index,const std::string& name) {
    auto leaf=name;
    for (auto& c:leaf)
        if (static_cast<unsigned char>(c)<32 || std::string_view("/\\:<>\"|?*").contains(c)) c='_';
    if (leaf.size()>160) {
        const auto dot=leaf.rfind('.');
        const auto suffix=dot!=leaf.npos && leaf.size()-dot<=25 ? leaf.substr(dot) : std::string();
        auto count=160-suffix.size();
        while (count && (static_cast<unsigned char>(leaf[count])&0xc0)==0x80) --count;
        leaf.resize(count);
        leaf+=suffix;
    }
    return "Society-"+id+'-'+std::to_string(index)+'-'+(leaf.empty()?"photo":leaf);
}
/// Recover only the provider-generated name; unrelated assets remain local.
std::string importedPhotoId(const std::string& name) {
    if (!name.starts_with("Society-") || name.size()<76 || name[72]!='-' ||
        name[73]<'0' || name[73]>'7' || name[74]!='-') return {};
    const auto id=name.substr(8,64);
    if (!std::ranges::all_of(id,[](unsigned char c){return (c>='0'&&c<='9')||(c>='a'&&c<='f');})) return {};
    return id;
}
/// Untranslated tokens form the persistent presentation contract.
std::string accessName(Access access) {
    switch (access) {
        case Access::Full: return "full";
        case Access::Limited: return "limited";
        case Access::NotDetermined: return "notDetermined";
        case Access::Denied: return "denied";
        default: return "unsupported";
    }
}
}
