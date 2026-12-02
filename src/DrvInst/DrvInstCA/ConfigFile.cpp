/*
 * Copyright (C) 2023 Red Hat, Inc.
 *
 * Written By: Vadim Rozenfeld <vrozenfe@redhat.com>
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met :
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and / or other materials provided with the distribution.
 * 3. Neither the names of the copyright holders nor the names of their contributors
 *    may be used to endorse or promote products derived from this software
 *    without specific prior written permission.
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.IN NO EVENT SHALL THE COPYRIGHT HOLDERS OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */
#include "stdafx.h"
#include "configfile.h"
#include <shlobj.h>

ConfigFile::ConfigFile(std::wstring const& name)
{
    fileHandle = nullptr;
    fileName = name;
    readMode = false;
}

ConfigFile::~ConfigFile()
{
    Close();
}

bool ConfigFile::Open(bool read)
{
    readMode = read;
    if (!readMode)
    {
        // The configuration is written into the product's
        // installation directory, which does not exist yet when the
        // pre-upgrade backup runs: BackupConfig is an immediate
        // action sequenced before RemoveExistingProducts, hours
        // before CreateFolders builds the directory tree, and a
        // custom INSTALLERDIR (e.g. D:\WGT) has never existed at
        // all.  Create the parent chain explicitly - an upgrade
        // with a custom target directory would otherwise skip the
        // backup with ENOENT and lose the settings silently.
        const size_t last_sep = fileName.find_last_of(L"\\/");
        if (last_sep != std::wstring::npos && last_sep > 0)
        {
            std::wstring dir = fileName.substr(0, last_sep);
            int res = SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
            if ((res != ERROR_SUCCESS) && (res != ERROR_ALREADY_EXISTS))
            {
                // Log and let the open below report the failure: the
                // directory may exist with a benign error code, and
                // the open is the authoritative check
                LogReport(S_OK, L"SHCreateDirectoryExW failed with error %d "
                         L"creating %ws", res, dir.c_str());
            }
        }
    }
    // _wfopen_s returns 0 on success and a nonzero errno on failure
    errno_t err = _wfopen_s(&fileHandle, fileName.c_str(), readMode ? L"r" : L"w");
    if (err != 0)
    {
        // CRT call: the reason is the errno, not GetLastError, and
        // the log must name the file it could not open
        LogReport(S_OK, L"_wfopen_s failed with errno %d opening %ws",
                 err, fileName.c_str());
        return false;
    }
    return true;
}

bool ConfigFile::Close()
{
    if (fileHandle)
    {
        if(fclose(fileHandle) < 0)
        {
            // CRT call: the reason is the errno, not GetLastError, and
            // the log must name the file it could not close
            LogReport(S_OK, L"fclose failed with errno %d closing %ws",
                     errno, fileName.c_str());
            return false;
        }
        fileHandle = nullptr;
    }
    return true;
}

bool ConfigFile::ReadLine(std::wstring& line)
{
    if (fileHandle && readMode)
    {
        line.resize(1024);
        if (fgetws(const_cast<wchar_t*>(line.data()), (int)line.size(), fileHandle) != NULL) {
            // fgetws null-terminates inside the buffer: cut the string
            // at the terminator, then strip any trailing CR/LF. The file
            // is opened in text mode, so a CRLF pair on disk is read as
            // a single LF, while files written by WriteLine carry
            // CR CR LF on disk (the CR LF of the format string plus the
            // text-mode translation). Stripping from an unconditional
            // rfind for CR walked off the end of the string (npos) for
            // files with plain CRLF or LF endings, crashing the custom
            // action on externally rewritten configuration files.
            line.resize(wcslen(line.c_str()));
            while (!line.empty() &&
                   ((line.back() == L'\r') || (line.back() == L'\n')))
            {
                line.pop_back();
            }
            return true;
        }
    }
    return false;
}

bool ConfigFile::WriteLine(wchar_t const* const fmt, ...)
{
    bool res = true;
    if (fileHandle && !readMode)
    {
        wchar_t wcstr[1024];
        va_list list;
        va_start(list, fmt);
        int formatted = vswprintf(wcstr, 1024, fmt, list);
        va_end(list);

        // A record longer than the buffer must fail under both
        // return conventions: C99 vswprintf returns a negative
        // value on truncation, while the C11/snprintf-aligned CRT
        // (what the UCRT implements) returns the number of
        // characters that would have been needed - a positive
        // value.  A successful write can never return the buffer
        // size or more, so this admits no false positives, and a
        // truncated record can never pass for a written one.
        if ((formatted < 0) ||
            (formatted >= (int)(sizeof(wcstr) / sizeof(wcstr[0]))))
        {
            // The record did not fit or could not be formatted, so
            // it must not be written: treat it as failed here, like
            // a failed write below
            LogReport(S_OK, L"vswprintf failed with errno %d writing to %ws",
                     errno, fileName.c_str());
            m_write_failed = true;
            res = false;
        }
        else if (_ftprintf(fileHandle, wcstr) < 0)
        {
            // CRT call: the reason is the errno, not GetLastError, and
            // the log must name the file and the record it was writing
            LogReport(S_OK, L"_ftprintf failed with errno %d writing "
                     L"'%ws' to %ws", errno, wcstr, fileName.c_str());
            m_write_failed = true;
            res = false;
        }
    }
    return res;
}
