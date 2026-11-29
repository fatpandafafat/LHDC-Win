#include "driver_store.hpp"
#include "host/json.hpp"
#include <windows.h>
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <vector>
namespace {
std::string narrow(const std::wstring& text) {
    if (text.empty()) return {};
    const int size=WideCharToMultiByte(CP_UTF8,0,text.c_str(),-1,nullptr,0,nullptr,nullptr);
    if (size<=1) return {};
    std::string out(static_cast<std::size_t>(size-1),'\0');
    WideCharToMultiByte(CP_UTF8,0,text.c_str(),-1,out.data(),size,nullptr,nullptr);
    return out;
}
std::wstring lower(std::wstring text) {
    std::transform(text.begin(),text.end(),text.begin(),[](wchar_t c){ return static_cast<wchar_t>(::towlower(c)); });
    return text;
}
std::wstring read_inf(const std::filesystem::path& path) {
    std::ifstream file(path,std::ios::binary);
    if (!file) return {};
    const std::vector<char> raw((std::istreambuf_iterator<char>(file)),std::istreambuf_iterator<char>());
    if (raw.size()>=2 && static_cast<unsigned char>(raw[0])==0xFF && static_cast<unsigned char>(raw[1])==0xFE) {
        std::wstring text((raw.size()-2)/2,L'\0');
        for (std::size_t i=0;i<text.size();++i)
            text[i]=static_cast<wchar_t>(static_cast<unsigned char>(raw[2+i*2])|(static_cast<unsigned char>(raw[3+i*2])<<8));
        return text;
    }
    const std::string bytes(raw.begin(),raw.end());
    const int size=MultiByteToWideChar(CP_ACP,0,bytes.c_str(),-1,nullptr,0);
    if (size<=1) return {};
    std::wstring text(static_cast<std::size_t>(size-1),L'\0');
    MultiByteToWideChar(CP_ACP,0,bytes.c_str(),-1,text.data(),size);
    return text;
}
// A published OEM INF keeps the Add Service line of the package it was
// generated from, so the service names of this project can be read from it.
bool declares_service(const std::wstring& text,const wchar_t* service) {
    std::wstring line;
    std::size_t start=0;
    while (start<=text.size()) {
        const auto end=text.find(L'\n',start);
        const auto piece=text.substr(start,end==std::wstring::npos?std::wstring::npos:end-start);
        const auto lowered=lower(piece);
        if (lowered.find(L"addservice")!=std::wstring::npos && lowered.find(lower(service))!=std::wstring::npos) return true;
        if (end==std::wstring::npos) break;
        start=end+1;
    }
    return false;
}
std::filesystem::path windows_directory() {
    std::vector<wchar_t> root(MAX_PATH);
    const auto size=GetWindowsDirectoryW(root.data(),static_cast<UINT>(root.size()));
    if (!size || size>=root.size()) return {};
    return std::filesystem::path(root.data());
}
int run_pnputil(const std::filesystem::path& pnputil,const std::wstring& oem_inf) {
    std::wstring command=L"\""+pnputil.wstring()+L"\" /delete-driver \""+oem_inf+L"\" /uninstall /force";
    STARTUPINFOW startup{};
    startup.cb=sizeof(startup);
    startup.dwFlags=STARTF_USESHOWWINDOW;
    startup.wShowWindow=SW_HIDE;
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(nullptr,command.data(),nullptr,nullptr,FALSE,CREATE_NO_WINDOW,nullptr,nullptr,&startup,&process)) return -1;
    WaitForSingleObject(process.hProcess,120000);
    DWORD code=0;
    GetExitCodeProcess(process.hProcess,&code);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return static_cast<int>(code);
}
}
namespace lhdc {
int remove_superseded_packages(const wchar_t* service,const wchar_t* keep_inf_name) {
    const auto root=windows_directory();
    if (root.empty()) return 0;
    const auto inf_directory=root/L"INF";
    const auto pnputil=root/L"System32"/L"pnputil.exe";
    if (!std::filesystem::is_regular_file(pnputil)) return 0;
    const std::wstring keep=lower(keep_inf_name?keep_inf_name:L"");
    int removed=0;
    WIN32_FIND_DATAW found{};
    const auto pattern=(inf_directory/L"oem*.inf").wstring();
    HANDLE search=FindFirstFileW(pattern.c_str(),&found);
    if (search==INVALID_HANDLE_VALUE) return 0;
    do {
        const auto name=std::wstring(found.cFileName);
        if (lower(name)==keep) continue;
        const auto text=read_inf(inf_directory/name);
        if (text.empty()) continue;
        if (!declares_service(text,service)) continue;
        const auto code=run_pnputil(pnputil,name);
        std::cout << "{\"event\":\"superseded_package\",\"inf\":" << json_string(narrow(name))
            << ",\"service\":" << json_string(narrow(service))
            << ",\"removed\":" << ((code==0)?"true":"false") << ",\"exit_code\":" << code << "}\n";
        if (code==0) ++removed;
    } while (FindNextFileW(search,&found));
    FindClose(search);
    if (removed) std::cout << "{\"event\":\"superseded_packages_removed\",\"service\":" << json_string(narrow(service))
        << ",\"count\":" << removed << "}\n";
    return removed;
}
}
