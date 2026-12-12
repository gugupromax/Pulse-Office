#pragma once
#include "archive_listing.h"
#include "../common/installed_tools.h"
#include "../common/ffmpeg_tool.h"
#include <charconv>
#include <cstdio>
#include <thread>
#include <string_view>

namespace pulse::preview {
// 7-Zip's technical list uses one key/value record per member. Never extract during preview.
inline bool ListInstalledSevenZip(const std::wstring& path, const std::wstring& format, std::wstring& output) {
    const auto exe = installed_tools::SevenZip(L"7z.exe");
    if (exe.empty()) return false;
    ffmpeg::LaunchOptions limits;
    limits.discard_stderr = true;
    limits.memory_limit = 256ull << 20;
    ffmpeg::Process process;
    if (!process.Start(exe,L"l -slt -ba -bd -sccUTF-8 -- " + ffmpeg::QuoteArgument(path),limits)) return false;
    std::string bytes;
    bool overflow = false;
    std::thread reader([&] {
        char block[8192];
        while (const auto n = process.ReadOut(block,sizeof(block))) {
            if (bytes.size()+n > (4u << 20)) { overflow = true; break; }
            bytes.append(block,n);
        }
    });
    const bool finished = process.Wait(2000);
    if (!finished) process.Terminate();
    reader.join();
    if (!finished || overflow || process.ExitCode()!=0) return false;
    std::vector<ArchiveListingEntry> entries;
    ArchiveListingEntry item;
    bool incomplete = false;
    auto finish = [&] {
        if (!item.path.empty()) entries.push_back(std::move(item));
        item = {};
    };
    std::string_view lines(bytes);
    while (!lines.empty()) {
        const auto end = lines.find('\n');
        auto line = lines.substr(0,end);
        lines.remove_prefix(end==lines.npos ? lines.size() : end+1);
        if (!line.empty() && line.back()=='\r') line.remove_suffix(1);
        if (line.empty()) {
            finish();
            if (entries.size()>=20000) { incomplete=true; break; }
            continue;
        }
        const auto sep=line.find(" = ");
        if (sep==line.npos) continue;
        const auto key=line.substr(0,sep), v=line.substr(sep+3);
        if (key=="Path") {
            if (v.empty() || v.size()>65536) return false;
            const int size=MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,v.data(),static_cast<int>(v.size()),nullptr,0);
            if (!size) return false;
            item.path.resize(size);
            MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,v.data(),static_cast<int>(v.size()),item.path.data(),size);
        } else if (key=="Size") std::from_chars(v.data(),v.data()+v.size(),item.size);
        else if (key=="Packed Size") std::from_chars(v.data(),v.data()+v.size(),item.packed);
        else if (key=="Folder" && v=="+") item.dir=true;
        else if (key=="Attributes" && v.starts_with("D")) item.dir=true;
        else if (key=="Encrypted") item.encrypted=(v=="+");
        else if (key=="Modified") {
            unsigned y,m,d,h,min;
            if (sscanf_s(std::string(v).c_str(),"%u-%u-%u %u:%u",&y,&m,&d,&h,&min)==5 &&
                y<=9999 && m>=1 && m<=12 && d>=1 && d<=31 && h<=23 && min<=59) {
                item.time.wYear=static_cast<WORD>(y); item.time.wMonth=static_cast<WORD>(m);
                item.time.wDay=static_cast<WORD>(d); item.time.wHour=static_cast<WORD>(h);
                item.time.wMinute=static_cast<WORD>(min); item.has_time=true;
            }
        }
    }
    finish();
    output=SerializeArchiveEntries(std::move(entries),format,incomplete);
    return true;
}
}
