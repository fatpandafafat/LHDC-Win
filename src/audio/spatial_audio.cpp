#include "spatial_audio.hpp"
// The property keys of the audio endpoint are declared by the SDK and defined
// by the translation unit that includes the interface definitions.
#include <initguid.h>
#include "windows_audio.hpp"
#include "transport/windows.hpp"
#include "host/json.hpp"
#include <propsys.h>
#include <array>
#include <cwctype>
#include <cstring>
#include <iostream>
#include <string>
#include <syncstream>
#include <vector>
namespace lhdc {
namespace {
// The renderer registration names the spatial renderers that the endpoint
// offers. The renderers are listed by their own properties, so the record is
// found by the property set it belongs to instead of by a fixed list.
constexpr wchar_t spatial_renderer_prefix[]=L"{a45429a4-aa63-4480-b7f8-3f2552daee93},";
// The property that names the renderer the endpoint offers.
constexpr PROPERTYKEY spatial_renderer_name={{0xa45429a4,0xaa63,0x4480,{0xb7,0xf8,0x3f,0x25,0x52,0xda,0xee,0x93}},2};
// The endpoint properties live in the device property store, which is backed
// by this registry key. The property store itself cannot delete a property,
// so the record is removed where it is stored.
constexpr wchar_t endpoint_render_path[]=L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\MMDevices\\Audio\\Render";
// The service worker already runs in a multithreaded apartment. A thread that
// holds one keeps the model it has, so a second initialization is not an
// error there.
class Apartment {
public:
    Apartment() {
        const auto result=CoInitializeEx(nullptr,COINIT_MULTITHREADED);
        owned_=SUCCEEDED(result);
        usable_=owned_||result==RPC_E_CHANGED_MODE;
    }
    ~Apartment() { if(owned_) CoUninitialize(); }
    bool usable() const { return usable_; }
private:
    bool owned_=false,usable_=false;
};
bool contains_ci(const std::wstring& text,const wchar_t* needle) {
    std::wstring haystack=text,pattern=needle;
    for(auto& c:haystack) c=static_cast<wchar_t>(towlower(c));
    for(auto& c:pattern) c=static_cast<wchar_t>(towlower(c));
    return haystack.find(pattern)!=std::wstring::npos;
}
std::wstring endpoint_properties_path(const std::string& id) {
    // The device id carries a prefix with the data flow and the device
    // state, so the registry key is the identifier that follows it.
    const auto device=audio_wide(id);
    const auto position=device.rfind(L"}.");
    const auto key=position==std::wstring::npos?device:device.substr(position+2);
    return std::wstring(endpoint_render_path)+L"\\"+key+L"\\Properties";
}
// The names of the properties that belong to the renderer registration.
std::vector<std::wstring> renderer_properties(const std::string& id) {
    std::vector<std::wstring> names;
    const auto path=endpoint_properties_path(id);
    HKEY key=nullptr;
    if(RegOpenKeyExW(HKEY_LOCAL_MACHINE,path.c_str(),0,KEY_QUERY_VALUE,&key)!=ERROR_SUCCESS) return names;
    for(DWORD index=0;;++index) {
        wchar_t name[256]{};
        DWORD size=static_cast<DWORD>(sizeof(name)/sizeof(wchar_t));
        const auto result=RegEnumValueW(key,index,name,&size,nullptr,nullptr,nullptr,nullptr);
        if(result==ERROR_NO_MORE_ITEMS) break;
        if(result!=ERROR_SUCCESS) break;
        if(_wcsnicmp(name,spatial_renderer_prefix,static_cast<int>(wcslen(spatial_renderer_prefix)))==0)
            names.emplace_back(name);
    }
    RegCloseKey(key);
    return names;
}
// The renderer name is stored in a text property. Some renderers register a
// blob instead, so a blob is scanned for the first readable run, in both the
// narrow and the wide encoding.
std::string readable_name(const PROPVARIANT& value) {
    if(value.vt==VT_LPWSTR&&value.pwszVal) return audio_utf8(value.pwszVal);
    if(value.vt==VT_LPSTR&&value.pszVal) return value.pszVal;
    if(value.vt!=VT_BLOB||!value.blob.pBlobData) return {};
    const auto* bytes=static_cast<const unsigned char*>(value.blob.pBlobData);
    std::string narrow;
    std::wstring wide;
    for(unsigned long index=0;index<value.blob.cbSize;++index) {
        const auto c=bytes[index];
        if(c>=32&&c<127) { narrow+=static_cast<char>(c); continue; }
        if(narrow.size()>=4) return narrow;
        narrow.clear();
    }
    if(narrow.size()>=4) return narrow;
    for(unsigned long index=0;index+1<value.blob.cbSize;index+=2) {
        const auto c=static_cast<unsigned short>(bytes[index]|(bytes[index+1]<<8));
        if(c>=32&&c<127) { wide+=static_cast<wchar_t>(c); continue; }
        if(wide.size()>=4) break;
        wide.clear();
    }
    if(wide.size()>=4) return audio_utf8(wide.c_str());
    return {};
}
struct Endpoint {
    ComPtr<IMMDevice> device;
    std::string id;
};
// The headphone endpoint is the one the driver published. It is found by the
// adapter identity, which carries the driver instance of the audio filter.
bool find_headphone_endpoint(Endpoint& endpoint) {
    ComPtr<IMMDeviceEnumerator> enumerator;
    audio_check(CoCreateInstance(__uuidof(MMDeviceEnumerator),nullptr,CLSCTX_ALL,IID_PPV_ARGS(&enumerator)),"Audio enumerator creation");
    ComPtr<IMMDeviceCollection> devices;
    audio_check(enumerator->EnumAudioEndpoints(eRender,DEVICE_STATE_ACTIVE,&devices),"Playback endpoint enumeration");
    UINT count=0; audio_check(devices->GetCount(&count),"Playback endpoint count");
    for(UINT index=0;index<count;++index) {
        ComPtr<IMMDevice> device;
        audio_check(devices->Item(index,&device),"Playback endpoint selection");
        // The adapter identity carries the driver instance of the audio
        // filter, which is the name the driver published the endpoint under.
        if(!contains_ci(audio_adapter_id(device.Get()),L"lhdcwin")) continue;
        LPWSTR id=nullptr;
        audio_check(device->GetId(&id),"Playback endpoint identity");
        std::unique_ptr<wchar_t,decltype(&CoTaskMemFree)> memory(id,&CoTaskMemFree);
        endpoint.device=device; endpoint.id=audio_utf8(id);
        return true;
    }
    return false;
}
SpatialAudioState read_state(const Endpoint& endpoint) {
    SpatialAudioState state;
    state.endpoint_present=true;
    state.renderer_registered=!renderer_properties(endpoint.id).empty();
    ComPtr<IPropertyStore> store;
    audio_check(endpoint.device->OpenPropertyStore(STGM_READ,&store),"Playback endpoint properties");
    PROPVARIANT name{};
    if(store->GetValue(spatial_renderer_name,&name)==S_OK) {
        state.renderer=readable_name(name);
    }
    PropVariantClear(&name);
    PROPVARIANT disabled{};
    if(store->GetValue(PKEY_AudioEndpoint_Disable_SysFx,&disabled)==S_OK) {
        state.system_effects_disabled=disabled.vt==VT_UI4&&disabled.ulVal==ENDPOINT_SYSFX_DISABLED;
        if(disabled.vt==VT_BOOL&&disabled.boolVal==VARIANT_TRUE) state.system_effects_disabled=true;
    }
    PropVariantClear(&disabled);
    return state;
}
// Removes the renderer registration from the property store backing the
// endpoint, so the endpoint offers no spatial renderer at all.
bool remove_renderer_record(const std::string& id) {
    const auto names=renderer_properties(id);
    if(names.empty()) return false;
    const auto path=endpoint_properties_path(id);
    HKEY key=nullptr;
    if(RegOpenKeyExW(HKEY_LOCAL_MACHINE,path.c_str(),0,KEY_SET_VALUE,&key)!=ERROR_SUCCESS)
        throw std::runtime_error("The endpoint properties could not be opened");
    bool removed=false;
    for(const auto& name:names) {
        const auto result=RegDeleteValueW(key,name.c_str());
        if(result==ERROR_SUCCESS) removed=true;
        else if(result!=ERROR_FILE_NOT_FOUND) {
            RegCloseKey(key);
            throw WindowsError("Spatial renderer record removal",result);
        }
    }
    RegCloseKey(key);
    return removed;
}
// The system effect chain carries the spatial renderers. Disabling it keeps
// every renderer out of the endpoint, including one that registers again.
bool set_system_effects(const Endpoint& endpoint,bool disabled) {
    ComPtr<IPropertyStore> store;
    audio_check(endpoint.device->OpenPropertyStore(STGM_READWRITE,&store),"Playback endpoint properties");
    PROPVARIANT value{};
    value.vt=VT_UI4;
    value.ulVal=disabled?ENDPOINT_SYSFX_DISABLED:ENDPOINT_SYSFX_ENABLED;
    const auto result=store->SetValue(PKEY_AudioEndpoint_Disable_SysFx,value);
    PropVariantClear(&value);
    return SUCCEEDED(result);
}
}
SpatialAudioState spatial_audio_state() {
    Apartment apartment;
    if(!apartment.usable()) throw std::runtime_error("Audio COM initialization failed");
    Endpoint endpoint;
    if(!find_headphone_endpoint(endpoint)) return {};
    return read_state(endpoint);
}
void inspect_spatial_audio() {
    const auto state=spatial_audio_state();
    std::osyncstream(std::cout)<<"{\"event\":\"spatial_audio\",\"endpoint_present\":"<<(state.endpoint_present?"true":"false")
        <<",\"renderer_registered\":"<<(state.renderer_registered?"true":"false")
        <<",\"renderer\":"<<json_string(state.renderer)
        <<",\"system_effects_disabled\":"<<(state.system_effects_disabled?"true":"false")<<"}"<<std::endl;
}
bool apply_spatial_audio_policy(bool force_off) {
    Apartment apartment;
    if(!apartment.usable()) throw std::runtime_error("Audio COM initialization failed");
    Endpoint endpoint;
    if(!find_headphone_endpoint(endpoint)) return false;
    const auto before=read_state(endpoint);
    bool changed=false;
    if(force_off) {
        if(before.renderer_registered) {
            if(!remove_renderer_record(endpoint.id)) throw std::runtime_error("The spatial renderer record could not be removed");
            changed=true;
        }
        if(!before.system_effects_disabled) {
            if(!set_system_effects(endpoint,true)) throw std::runtime_error("The system effect chain could not be disabled");
            changed=true;
        }
    } else if(before.system_effects_disabled) {
        if(!set_system_effects(endpoint,false)) throw std::runtime_error("The system effect chain could not be restored");
        changed=true;
    }
    const auto after=read_state(endpoint);
    // The policy runs every few seconds, so the report only appears when the
    // state of the endpoint actually changed.
    static bool reported=false;
    static bool last_forced=false,last_registered=false,last_disabled=false;
    const bool changed_state=!reported||last_forced!=force_off||
        last_registered!=after.renderer_registered||last_disabled!=after.system_effects_disabled;
    reported=true;
    last_forced=force_off; last_registered=after.renderer_registered; last_disabled=after.system_effects_disabled;
    if(changed_state)
        std::osyncstream(std::cout)<<"{\"event\":\"spatial_audio_policy\",\"forced\":"<<(force_off?"true":"false")
            <<",\"endpoint_present\":"<<(after.endpoint_present?"true":"false")
            <<",\"renderer_registered\":"<<(after.renderer_registered?"true":"false")
            <<",\"renderer\":"<<json_string(after.renderer)
            <<",\"system_effects_disabled\":"<<(after.system_effects_disabled?"true":"false")
            <<",\"changed\":"<<(changed?"true":"false")<<"}"<<std::endl;
    return changed;
}
}
