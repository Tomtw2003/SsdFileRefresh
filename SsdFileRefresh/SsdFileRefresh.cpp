#define NOMINMAX
#include <windows.h>
#include <bcrypt.h>

#include <filesystem>
#include <fstream>
#include <iostream>
#include <vector>
#include <string>
#include <chrono>
#include <iomanip>
#include <sstream>
#include <system_error>

#pragma comment(lib, "bcrypt.lib")

namespace fs = std::filesystem;

// ============================================================
// 設定參數
// ============================================================

// 每次讀取大小。4MB 比較適合抓大檔案讀取卡頓。
constexpr size_t kBufferSize = 4 * 1024 * 1024;

// 單次 CreateFileW 超過此時間，視為 open 慢。
constexpr DWORD kSlowOpenMs = 100;

// 單次 ReadFile 超過此時間，視為 read 慢。
constexpr DWORD kSlowReadMs = 100;

// 小檔案整體讀取超過此時間，視為可疑。
// 小檔案不看 MB/s，但仍看絕對耗時。
constexpr DWORD kSlowSmallFileTotalMs = 300;

// 大於此大小才看平均 MB/s。
// 目前 scan 遇慢就跳下一檔，所以這個版本不特別計算平均速度。
constexpr uint64_t kLargeFileSize = 64ull * 1024 * 1024;

// 是否寫 UTF-8 BOM 到 slow list。
// Windows Notepad 比較容易辨識 UTF-8。
constexpr bool kWriteUtf8Bom = true;

struct FileProgressState
{
  bool active = false;
  int processedFileCount = 0;
  size_t lastLineLength = 0;
  std::chrono::steady_clock::time_point lastPrintTime{};
};

FileProgressState g_fileProgress;

void PrintFileProgressLine()
{
  std::string line =
    "\xE5\xB7\xB2\xE8\x99\x95\xE7\x90\x86 " +
    std::to_string(g_fileProgress.processedFileCount) +
    " \xE6\xAA\x94\xE6\xA1\x88";

  std::cout << '\r' << line;

  if (g_fileProgress.lastLineLength > line.size())
  {
    std::cout << std::string(g_fileProgress.lastLineLength - line.size(), ' ');
    std::cout << '\r' << line;
  }

  std::cout.flush();
  g_fileProgress.lastLineLength = line.size();
}

void BeginFileProgress()
{
  g_fileProgress.active = true;
  g_fileProgress.processedFileCount = 0;
  g_fileProgress.lastLineLength = 0;
  g_fileProgress.lastPrintTime = std::chrono::steady_clock::now();
  PrintFileProgressLine();
}

void MaybePrintFileProgress(bool force = false)
{
  if (!g_fileProgress.active)
    return;

  auto now = std::chrono::steady_clock::now();

  if (!force &&
    now - g_fileProgress.lastPrintTime < std::chrono::seconds(1))
  {
    return;
  }

  g_fileProgress.lastPrintTime = now;
  PrintFileProgressLine();
}

void IncrementFileProgress()
{
  if (!g_fileProgress.active)
    return;

  g_fileProgress.processedFileCount++;
  MaybePrintFileProgress();
}

void ClearFileProgressLine()
{
  if (!g_fileProgress.active || g_fileProgress.lastLineLength == 0)
    return;

  std::cout << '\r'
    << std::string(g_fileProgress.lastLineLength, ' ')
    << '\r';
  std::cout.flush();
  g_fileProgress.lastLineLength = 0;
}

void EndFileProgress()
{
  if (!g_fileProgress.active)
    return;

  MaybePrintFileProgress(true);
  ClearFileProgressLine();

  g_fileProgress = FileProgressState{};
}

// ============================================================
// Console / UTF-8
// ============================================================

void InitConsoleUtf8()
{
  SetConsoleOutputCP(CP_UTF8);
  SetConsoleCP(CP_UTF8);

  std::ios::sync_with_stdio(false);
}

// UTF-8 string -> UTF-16 wstring
std::wstring ToWString(const std::string& s)
{
  if (s.empty())
    return {};

  int len = MultiByteToWideChar(
    CP_UTF8,
    MB_ERR_INVALID_CHARS,
    s.data(),
    static_cast<int>(s.size()),
    nullptr,
    0);

  if (len <= 0)
    return {};

  std::wstring ws(len, L'\0');

  MultiByteToWideChar(
    CP_UTF8,
    MB_ERR_INVALID_CHARS,
    s.data(),
    static_cast<int>(s.size()),
    ws.data(),
    len);

  return ws;
}

// UTF-16 wstring -> UTF-8 string
std::string ToUtf8(const std::wstring& ws)
{
  if (ws.empty())
    return {};

  int len = WideCharToMultiByte(
    CP_UTF8,
    0,
    ws.data(),
    static_cast<int>(ws.size()),
    nullptr,
    0,
    nullptr,
    nullptr);

  if (len <= 0)
    return {};

  std::string s(len, '\0');

  WideCharToMultiByte(
    CP_UTF8,
    0,
    ws.data(),
    static_cast<int>(ws.size()),
    s.data(),
    len,
    nullptr,
    nullptr);

  return s;
}

std::string PathToUtf8(const fs::path& path)
{
  return ToUtf8(path.wstring());
}

std::string LastErrorText(DWORD err = GetLastError())
{
  LPWSTR buffer = nullptr;

  FormatMessageW(
    FORMAT_MESSAGE_ALLOCATE_BUFFER |
    FORMAT_MESSAGE_FROM_SYSTEM |
    FORMAT_MESSAGE_IGNORE_INSERTS,
    nullptr,
    err,
    MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
    reinterpret_cast<LPWSTR>(&buffer),
    0,
    nullptr);

  std::wstring msg = buffer ? buffer : L"Unknown error";

  if (buffer)
    LocalFree(buffer);

  while (!msg.empty() && (msg.back() == '\n' || msg.back() == '\r'))
    msg.pop_back();

  return ToUtf8(msg);
}

// ============================================================
// File helpers
// ============================================================

bool IsRegularFile(const fs::path& path)
{
  std::error_code ec;
  return fs::is_regular_file(path, ec);
}

uint64_t GetFileSize64(const fs::path& path)
{
  std::error_code ec;
  auto size = fs::file_size(path, ec);

  if (ec)
    return 0;

  return static_cast<uint64_t>(size);
}

bool FileExists(const fs::path& path)
{
  std::error_code ec;
  return fs::exists(path, ec);
}

bool DeleteFileIfExists(const fs::path& path)
{
  if (!FileExists(path))
    return true;

  DWORD attr = GetFileAttributesW(path.c_str());

  if (attr != INVALID_FILE_ATTRIBUTES)
  {
    attr &= ~FILE_ATTRIBUTE_READONLY;
    SetFileAttributesW(path.c_str(), attr);
  }

  return DeleteFileW(path.c_str()) == TRUE;
}

bool RemoveReadOnlyAttribute(const fs::path& path)
{
  DWORD attr = GetFileAttributesW(path.c_str());

  if (attr == INVALID_FILE_ATTRIBUTES)
    return false;

  if ((attr & FILE_ATTRIBUTE_READONLY) == 0)
    return true;

  attr &= ~FILE_ATTRIBUTE_READONLY;

  return SetFileAttributesW(path.c_str(), attr) == TRUE;
}

bool RestoreAttributes(const fs::path& path, DWORD originalAttr)
{
  if (originalAttr == INVALID_FILE_ATTRIBUTES)
    return false;

  return SetFileAttributesW(path.c_str(), originalAttr) == TRUE;
}

bool ReadFileTimes(
  const fs::path& path,
  FILETIME& creationTime,
  FILETIME& lastAccessTime,
  FILETIME& lastWriteTime)
{
  HANDLE hFile = CreateFileW(
    path.c_str(),
    GENERIC_READ,
    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
    nullptr,
    OPEN_EXISTING,
    FILE_ATTRIBUTE_NORMAL,
    nullptr);

  if (hFile == INVALID_HANDLE_VALUE)
    return false;

  BOOL ok = GetFileTime(
    hFile,
    &creationTime,
    &lastAccessTime,
    &lastWriteTime);

  CloseHandle(hFile);

  return ok == TRUE;
}

bool WriteFileTimes(
  const fs::path& path,
  const FILETIME& creationTime,
  const FILETIME& lastAccessTime,
  const FILETIME& lastWriteTime)
{
  HANDLE hFile = CreateFileW(
    path.c_str(),
    FILE_WRITE_ATTRIBUTES,
    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
    nullptr,
    OPEN_EXISTING,
    FILE_ATTRIBUTE_NORMAL,
    nullptr);

  if (hFile == INVALID_HANDLE_VALUE)
    return false;

  BOOL ok = SetFileTime(
    hFile,
    &creationTime,
    &lastAccessTime,
    &lastWriteTime);

  CloseHandle(hFile);

  return ok == TRUE;
}

// ============================================================
// SHA256
// ============================================================

std::string BytesToHex(const std::vector<unsigned char>& data)
{
  std::ostringstream oss;

  for (unsigned char b : data)
  {
    oss << std::hex
      << std::setw(2)
      << std::setfill('0')
      << static_cast<int>(b);
  }

  return oss.str();
}

bool ComputeSHA256(const fs::path& path, std::string& outHash)
{
  outHash.clear();

  HANDLE hFile = CreateFileW(
    path.c_str(),
    GENERIC_READ,
    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
    nullptr,
    OPEN_EXISTING,
    FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
    nullptr);

  if (hFile == INVALID_HANDLE_VALUE)
  {
    std::cerr << "\r" << "HASH_OPEN_FAIL file=" << PathToUtf8(path)
      << " error=" << LastErrorText() << "\n";
    return false;
  }

  BCRYPT_ALG_HANDLE hAlg = nullptr;
  BCRYPT_HASH_HANDLE hHash = nullptr;

  DWORD objectLength = 0;
  DWORD hashLength = 0;
  DWORD cbData = 0;

  NTSTATUS status = BCryptOpenAlgorithmProvider(
    &hAlg,
    BCRYPT_SHA256_ALGORITHM,
    nullptr,
    0);

  if (status != 0)
  {
    CloseHandle(hFile);
    return false;
  }

  status = BCryptGetProperty(
    hAlg,
    BCRYPT_OBJECT_LENGTH,
    reinterpret_cast<PUCHAR>(&objectLength),
    sizeof(objectLength),
    &cbData,
    0);

  if (status != 0)
  {
    BCryptCloseAlgorithmProvider(hAlg, 0);
    CloseHandle(hFile);
    return false;
  }

  status = BCryptGetProperty(
    hAlg,
    BCRYPT_HASH_LENGTH,
    reinterpret_cast<PUCHAR>(&hashLength),
    sizeof(hashLength),
    &cbData,
    0);

  if (status != 0)
  {
    BCryptCloseAlgorithmProvider(hAlg, 0);
    CloseHandle(hFile);
    return false;
  }

  std::vector<unsigned char> hashObject(objectLength);
  std::vector<unsigned char> hashValue(hashLength);

  status = BCryptCreateHash(
    hAlg,
    &hHash,
    hashObject.data(),
    objectLength,
    nullptr,
    0,
    0);

  if (status != 0)
  {
    BCryptCloseAlgorithmProvider(hAlg, 0);
    CloseHandle(hFile);
    return false;
  }

  std::vector<unsigned char> buffer(kBufferSize);

  while (true)
  {
    MaybePrintFileProgress();

    DWORD readBytes = 0;

    if (!ReadFile(
      hFile,
      buffer.data(),
      static_cast<DWORD>(buffer.size()),
      &readBytes,
      nullptr))
    {
      std::cerr << "\r" << "HASH_READ_FAIL file=" << PathToUtf8(path)
        << " error=" << LastErrorText() << "\n";

      BCryptDestroyHash(hHash);
      BCryptCloseAlgorithmProvider(hAlg, 0);
      CloseHandle(hFile);
      return false;
    }

    if (readBytes == 0)
      break;

    status = BCryptHashData(
      hHash,
      buffer.data(),
      readBytes,
      0);

    if (status != 0)
    {
      BCryptDestroyHash(hHash);
      BCryptCloseAlgorithmProvider(hAlg, 0);
      CloseHandle(hFile);
      return false;
    }
  }

  status = BCryptFinishHash(
    hHash,
    hashValue.data(),
    hashLength,
    0);

  if (status != 0)
  {
    BCryptDestroyHash(hHash);
    BCryptCloseAlgorithmProvider(hAlg, 0);
    CloseHandle(hFile);
    return false;
  }

  outHash = BytesToHex(hashValue);

  BCryptDestroyHash(hHash);
  BCryptCloseAlgorithmProvider(hAlg, 0);
  CloseHandle(hFile);

  return true;
}

bool CopyFileByStreamAndHash(
  const fs::path& src,
  const fs::path& dst,
  std::string& outSrcHash)
{
  outSrcHash.clear();

  HANDLE hSrc = CreateFileW(
    src.c_str(),
    GENERIC_READ,
    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
    nullptr,
    OPEN_EXISTING,
    FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
    nullptr);

  if (hSrc == INVALID_HANDLE_VALUE)
  {
    std::cerr << "\r" << "COPY_HASH_OPEN_SRC_FAIL file=" << PathToUtf8(src)
      << " error=" << LastErrorText() << "\n";
    return false;
  }

  HANDLE hDst = CreateFileW(
    dst.c_str(),
    GENERIC_WRITE,
    0,
    nullptr,
    CREATE_NEW,
    FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
    nullptr);

  if (hDst == INVALID_HANDLE_VALUE)
  {
    std::cerr << "\r" << "COPY_HASH_OPEN_DST_FAIL file=" << PathToUtf8(dst)
      << " error=" << LastErrorText() << "\n";

    CloseHandle(hSrc);
    return false;
  }

  BCRYPT_ALG_HANDLE hAlg = nullptr;
  BCRYPT_HASH_HANDLE hHash = nullptr;

  DWORD objectLength = 0;
  DWORD hashLength = 0;
  DWORD cbData = 0;

  NTSTATUS status = BCryptOpenAlgorithmProvider(
    &hAlg,
    BCRYPT_SHA256_ALGORITHM,
    nullptr,
    0);

  if (status != 0)
  {
    CloseHandle(hDst);
    CloseHandle(hSrc);
    DeleteFileIfExists(dst);
    return false;
  }

  status = BCryptGetProperty(
    hAlg,
    BCRYPT_OBJECT_LENGTH,
    reinterpret_cast<PUCHAR>(&objectLength),
    sizeof(objectLength),
    &cbData,
    0);

  if (status != 0)
  {
    BCryptCloseAlgorithmProvider(hAlg, 0);
    CloseHandle(hDst);
    CloseHandle(hSrc);
    DeleteFileIfExists(dst);
    return false;
  }

  status = BCryptGetProperty(
    hAlg,
    BCRYPT_HASH_LENGTH,
    reinterpret_cast<PUCHAR>(&hashLength),
    sizeof(hashLength),
    &cbData,
    0);

  if (status != 0)
  {
    BCryptCloseAlgorithmProvider(hAlg, 0);
    CloseHandle(hDst);
    CloseHandle(hSrc);
    DeleteFileIfExists(dst);
    return false;
  }

  std::vector<unsigned char> hashObject(objectLength);
  std::vector<unsigned char> hashValue(hashLength);

  status = BCryptCreateHash(
    hAlg,
    &hHash,
    hashObject.data(),
    objectLength,
    nullptr,
    0,
    0);

  if (status != 0)
  {
    BCryptCloseAlgorithmProvider(hAlg, 0);
    CloseHandle(hDst);
    CloseHandle(hSrc);
    DeleteFileIfExists(dst);
    return false;
  }

  std::vector<unsigned char> buffer(kBufferSize);

  bool ok = true;

  while (true)
  {
    MaybePrintFileProgress();

    DWORD readBytes = 0;

    if (!ReadFile(
      hSrc,
      buffer.data(),
      static_cast<DWORD>(buffer.size()),
      &readBytes,
      nullptr))
    {
      std::cerr << "\r" << "COPY_HASH_READ_FAIL file=" << PathToUtf8(src)
        << " error=" << LastErrorText() << "\n";
      ok = false;
      break;
    }

    if (readBytes == 0)
      break;

    status = BCryptHashData(
      hHash,
      buffer.data(),
      readBytes,
      0);

    if (status != 0)
    {
      std::cerr << "\r" << "COPY_HASH_HASH_FAIL file=" << PathToUtf8(src) << "\n";
      ok = false;
      break;
    }

    DWORD written = 0;

    if (!WriteFile(
      hDst,
      buffer.data(),
      readBytes,
      &written,
      nullptr) ||
      written != readBytes)
    {
      std::cerr << "\r" << "COPY_HASH_WRITE_FAIL file=" << PathToUtf8(dst)
        << " error=" << LastErrorText() << "\n";
      ok = false;
      break;
    }
  }

  if (ok)
  {
    status = BCryptFinishHash(
      hHash,
      hashValue.data(),
      hashLength,
      0);

    if (status != 0)
    {
      std::cerr << "\r" << "COPY_HASH_FINISH_FAIL file=" << PathToUtf8(src) << "\n";
      ok = false;
    }
    else
    {
      outSrcHash = BytesToHex(hashValue);
    }
  }

  FlushFileBuffers(hDst);

  BCryptDestroyHash(hHash);
  BCryptCloseAlgorithmProvider(hAlg, 0);

  CloseHandle(hDst);
  CloseHandle(hSrc);

  if (!ok)
  {
    DeleteFileIfExists(dst);
    outSrcHash.clear();
  }

  return ok;
}
// ============================================================
// slow list UTF-8 output/input
// ============================================================

bool WriteSlowListLine(
  std::ofstream& out,
  const std::string& reason,
  DWORD elapsedMs,
  uint64_t offset,
  uint64_t fileSize,
  const fs::path& file)
{
  const std::string pathUtf8 = PathToUtf8(file);

  // 格式：
  // REASON|ms|offset|size|path
  //
  // 注意：path 理論上可能包含 | 字元。
  // rewrite 時會取第 5 欄之後全部作為 path。
  std::ostringstream oss;
  oss << reason << "|"
    << elapsedMs << "|"
    << offset << "|"
    << fileSize << "|"
    << pathUtf8 << "\n";

  const std::string line = oss.str();

  out.write(line.data(), static_cast<std::streamsize>(line.size()));
  out.flush();

  if (!out)
  {
    std::cerr << "\r" << "WRITE_SLOW_LIST_FAIL file=" << pathUtf8 << "\n";
    return false;
  }

  return true;
}

std::string TrimLineEnd(std::string line)
{
  while (!line.empty() && (line.back() == '\n' || line.back() == '\r'))
    line.pop_back();

  return line;
}

void RemoveUtf8BomIfPresent(std::string& line)
{
  if (line.size() >= 3 &&
    static_cast<unsigned char>(line[0]) == 0xEF &&
    static_cast<unsigned char>(line[1]) == 0xBB &&
    static_cast<unsigned char>(line[2]) == 0xBF)
  {
    line.erase(0, 3);
  }
}

bool ParseSlowListPath(const std::string& line, fs::path& outPath)
{
  // 新格式：
  // REASON|ms|offset|size|path
  //
  // 舊格式：
  // path
  //
  // 為了相容舊 slow_files.txt：
  // 如果欄位不足，就整行當 path。

  size_t pos1 = line.find('|');

  if (pos1 == std::string::npos)
  {
    outPath = fs::path(ToWString(line));
    return !outPath.empty();
  }

  size_t pos2 = line.find('|', pos1 + 1);
  if (pos2 == std::string::npos)
  {
    outPath = fs::path(ToWString(line));
    return !outPath.empty();
  }

  size_t pos3 = line.find('|', pos2 + 1);
  if (pos3 == std::string::npos)
  {
    outPath = fs::path(ToWString(line));
    return !outPath.empty();
  }

  size_t pos4 = line.find('|', pos3 + 1);
  if (pos4 == std::string::npos)
  {
    outPath = fs::path(ToWString(line));
    return !outPath.empty();
  }

  std::string pathPart = line.substr(pos4 + 1);

  if (pathPart.empty())
    return false;

  outPath = fs::path(ToWString(pathPart));
  return !outPath.empty();
}

// ============================================================
// scan
// ============================================================

bool ScanFile(const fs::path& file, std::ofstream& slowList)
{
  uint64_t fileSize = GetFileSize64(file);

  if (fileSize == 0)
    return false;

  auto openStart = std::chrono::steady_clock::now();

  HANDLE hFile = CreateFileW(
    file.c_str(),
    GENERIC_READ,
    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
    nullptr,
    OPEN_EXISTING,
    FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
    nullptr);

  auto openEnd = std::chrono::steady_clock::now();

  DWORD openMs = static_cast<DWORD>(
    std::chrono::duration_cast<std::chrono::milliseconds>(
      openEnd - openStart).count());

  if (hFile == INVALID_HANDLE_VALUE)
  {
    std::cerr << "\r" << "OPEN_FAIL file=" << PathToUtf8(file)
      << " error=" << LastErrorText() << "\n";
    return false;
  }

  if (openMs >= kSlowOpenMs)
  {
    WriteSlowListLine(
      slowList,
      "OPEN_SLOW",
      openMs,
      0,
      fileSize,
      file);

    ClearFileProgressLine();
    std::cout << "OPEN_SLOW "
      << "ms=" << openMs
      << " size=" << fileSize
      << " file=" << PathToUtf8(file)
      << "\n";
    MaybePrintFileProgress(true);

    CloseHandle(hFile);

    // 遇到慢檔案後，不再繼續同一檔案。
    return true;
  }

  std::vector<unsigned char> buffer(kBufferSize);

  uint64_t offset = 0;
  uint64_t totalRead = 0;

  auto totalStart = std::chrono::steady_clock::now();

  while (true)
  {
    MaybePrintFileProgress();

    DWORD readBytes = 0;

    auto readStart = std::chrono::steady_clock::now();

    BOOL ok = ReadFile(
      hFile,
      buffer.data(),
      static_cast<DWORD>(buffer.size()),
      &readBytes,
      nullptr);

    auto readEnd = std::chrono::steady_clock::now();

    if (!ok)
    {
      std::cerr << "\r" << "READ_FAIL file=" << PathToUtf8(file)
        << " error=" << LastErrorText() << "\n";

      CloseHandle(hFile);
      return false;
    }

    if (readBytes == 0)
      break;

    DWORD readMs = static_cast<DWORD>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
        readEnd - readStart).count());

    if (readMs >= kSlowReadMs)
    {
      WriteSlowListLine(
        slowList,
        "READ_SLOW",
        readMs,
        offset,
        fileSize,
        file);

      ClearFileProgressLine();
      std::cout << "READ_SLOW "
        << "ms=" << readMs
        << " offset=" << offset
        << " readBytes=" << readBytes
        << " size=" << fileSize
        << " file=" << PathToUtf8(file)
        << "\n";
      MaybePrintFileProgress(true);

      CloseHandle(hFile);

      // 遇到慢檔案後，不再繼續同一檔案。
      return true;
    }

    offset += readBytes;
    totalRead += readBytes;
  }

  auto totalEnd = std::chrono::steady_clock::now();

  CloseHandle(hFile);

  DWORD totalMs = static_cast<DWORD>(
    std::chrono::duration_cast<std::chrono::milliseconds>(
      totalEnd - totalStart).count());

  // 小檔案不看 MB/s，但如果整體讀取耗時仍然異常，可以列入。
  if (fileSize < kLargeFileSize && totalMs >= kSlowSmallFileTotalMs)
  {
    WriteSlowListLine(
      slowList,
      "SMALL_FILE_SLOW",
      totalMs,
      0,
      fileSize,
      file);

    ClearFileProgressLine();
    std::cout << "SMALL_FILE_SLOW "
      << "ms=" << totalMs
      << " size=" << fileSize
      << " file=" << PathToUtf8(file)
      << "\n";
    MaybePrintFileProgress(true);

    return true;
  }

  return false;
}

int ScanRoot(const fs::path& root, const fs::path& outputList)
{
  std::ofstream slowList(outputList, std::ios::binary);

  if (!slowList)
  {
    std::cerr << "\r" << "Cannot open output list: "
      << PathToUtf8(outputList) << "\n";
    return 1;
  }

  if (kWriteUtf8Bom)
  {
    const unsigned char bom[] = { 0xEF, 0xBB, 0xBF };
    slowList.write(reinterpret_cast<const char*>(bom), sizeof(bom));
  }

  std::cout << "TASK scan"
    << " root=" << PathToUtf8(root)
    << " outputList=" << PathToUtf8(outputList)
    << "\n";

  int slowFileCount = 0;
  int checkedFileCount = 0;

  std::error_code ec;

  fs::recursive_directory_iterator it(
    root,
    fs::directory_options::skip_permission_denied,
    ec);

  if (ec)
  {
    std::cerr << "\r" << "Cannot iterate root: "
      << PathToUtf8(root)
      << " error=" << ec.message()
      << "\n";
    return 1;
  }

  fs::recursive_directory_iterator end;

  BeginFileProgress();

  for (; it != end; it.increment(ec))
  {
    if (ec)
    {
      ClearFileProgressLine();
      std::cerr << "\r" << "ITERATE_SKIP error=" << ec.message() << "\n";
      MaybePrintFileProgress(true);
      ec.clear();
      continue;
    }

    const fs::path p = it->path();

    if (!IsRegularFile(p))
      continue;

    checkedFileCount++;

    if (ScanFile(p, slowList))
      slowFileCount++;

    IncrementFileProgress();

    if (!slowList)
    {
      EndFileProgress();
      std::cerr << "\r" << "slowList stream broken, stop scan.\n";
      return 2;
    }
  }

  EndFileProgress();

  std::cout << "SCAN_DONE "
    << "checkedFileCount=" << checkedFileCount
    << " slowFileCount=" << slowFileCount
    << "\n";

  return 0;
}

fs::path MakePass2TempListPath(const fs::path& listFile)
{
  return fs::path(listFile.wstring() + L".tmp");
}

int Pass2FromList(const fs::path& listFile)
{
  std::ifstream in(listFile, std::ios::binary);

  if (!in)
  {
    std::cerr << "\r" << "Cannot open list file: "
      << PathToUtf8(listFile) << "\n";
    return 1;
  }

  const fs::path tmpList = MakePass2TempListPath(listFile);

  DeleteFileIfExists(tmpList);

  std::ofstream out(tmpList, std::ios::binary);

  if (!out)
  {
    std::cerr << "\r" << "Cannot open temp list: "
      << PathToUtf8(tmpList) << "\n";
    return 1;
  }

  if (kWriteUtf8Bom)
  {
    const unsigned char bom[] = { 0xEF, 0xBB, 0xBF };
    out.write(reinterpret_cast<const char*>(bom), sizeof(bom));
  }

  std::cout << "TASK pass2"
    << " listFile=" << PathToUtf8(listFile)
    << " tmpList=" << PathToUtf8(tmpList)
    << "\n";

  int checkedFileCount = 0;
  int slowFileCount = 0;
  int skipCount = 0;

  std::string line;

  BeginFileProgress();

  while (std::getline(in, line))
  {
    line = TrimLineEnd(line);
    RemoveUtf8BomIfPresent(line);

    if (line.empty())
      continue;

    fs::path file;

    if (!ParseSlowListPath(line, file))
    {
      ClearFileProgressLine();
      std::cerr << "\r" << "PARSE_LINE_FAIL line=" << line << "\n";
      MaybePrintFileProgress(true);
      skipCount++;
      IncrementFileProgress();
      continue;
    }

    if (!IsRegularFile(file))
    {
      ClearFileProgressLine();
      std::cerr << "\r" << "NOT_REGULAR_FILE file=" << PathToUtf8(file) << "\n";
      MaybePrintFileProgress(true);
      skipCount++;
      IncrementFileProgress();
      continue;
    }

    checkedFileCount++;

    if (ScanFile(file, out))
      slowFileCount++;

    IncrementFileProgress();

    if (!out)
    {
      EndFileProgress();
      std::cerr << "\r" << "temp list stream broken, stop pass2.\n";
      in.close();
      out.close();
      DeleteFileIfExists(tmpList);
      return 2;
    }
  }

  EndFileProgress();

  in.close();
  out.close();

  if (!out)
  {
    std::cerr << "\r" << "WRITE_TEMP_LIST_FAIL file="
      << PathToUtf8(tmpList) << "\n";
    DeleteFileIfExists(tmpList);
    return 2;
  }

  if (!MoveFileExW(
    tmpList.c_str(),
    listFile.c_str(),
    MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
  {
    std::cerr << "\r" << "REPLACE_LIST_FAIL file=" << PathToUtf8(listFile)
      << " tmpList=" << PathToUtf8(tmpList)
      << " error=" << LastErrorText() << "\n";
    DeleteFileIfExists(tmpList);
    return 2;
  }

  std::cout << "PASS2_DONE "
    << "checkedFileCount=" << checkedFileCount
    << " slowFileCount=" << slowFileCount
    << " skip=" << skipCount
    << "\n";

  return 0;
}

// ============================================================
// copy / rewrite
// ============================================================

bool CopyFileByStream(const fs::path& src, const fs::path& dst)
{
  HANDLE hSrc = CreateFileW(
    src.c_str(),
    GENERIC_READ,
    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
    nullptr,
    OPEN_EXISTING,
    FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
    nullptr);

  if (hSrc == INVALID_HANDLE_VALUE)
  {
    std::cerr << "\r" << "COPY_OPEN_SRC_FAIL file=" << PathToUtf8(src)
      << " error=" << LastErrorText() << "\n";
    return false;
  }

  HANDLE hDst = CreateFileW(
    dst.c_str(),
    GENERIC_WRITE,
    0,
    nullptr,
    CREATE_NEW,
    FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
    nullptr);

  if (hDst == INVALID_HANDLE_VALUE)
  {
    std::cerr << "\r" << "COPY_OPEN_DST_FAIL file=" << PathToUtf8(dst)
      << " error=" << LastErrorText() << "\n";

    CloseHandle(hSrc);
    return false;
  }

  std::vector<unsigned char> buffer(kBufferSize);

  bool ok = true;

  while (true)
  {
    DWORD readBytes = 0;

    if (!ReadFile(
      hSrc,
      buffer.data(),
      static_cast<DWORD>(buffer.size()),
      &readBytes,
      nullptr))
    {
      std::cerr << "\r" << "COPY_READ_FAIL file=" << PathToUtf8(src)
        << " error=" << LastErrorText() << "\n";
      ok = false;
      break;
    }

    if (readBytes == 0)
      break;

    DWORD written = 0;

    if (!WriteFile(
      hDst,
      buffer.data(),
      readBytes,
      &written,
      nullptr) ||
      written != readBytes)
    {
      std::cerr << "\r" << "COPY_WRITE_FAIL file=" << PathToUtf8(dst)
        << " error=" << LastErrorText() << "\n";
      ok = false;
      break;
    }
  }

  FlushFileBuffers(hDst);

  CloseHandle(hDst);
  CloseHandle(hSrc);

  if (!ok)
    DeleteFileIfExists(dst);

  return ok;
}

bool SafeRewriteFile(const fs::path& file)
{
  if (!IsRegularFile(file))
  {
    std::cerr << "\r" << "NOT_REGULAR_FILE file=" << PathToUtf8(file) << "\n";
    return false;
  }

  const std::wstring fileName = file.filename().wstring();

  fs::path tmp = file.parent_path() / (fileName + L".rewrite_tmp");
  fs::path bak = file.parent_path() / (fileName + L".rewrite_bak");

  DeleteFileIfExists(tmp);
  DeleteFileIfExists(bak);

  DWORD originalAttr = GetFileAttributesW(file.c_str());

  if (originalAttr == INVALID_FILE_ATTRIBUTES)
  {
    std::cerr << "\r" << "GET_ATTR_FAIL file=" << PathToUtf8(file)
      << " error=" << LastErrorText() << "\n";
    return false;
  }

  FILETIME creationTime{};
  FILETIME lastAccessTime{};
  FILETIME lastWriteTime{};

  if (!ReadFileTimes(file, creationTime, lastAccessTime, lastWriteTime))
  {
    std::cerr << "\r" << "READ_FILE_TIME_FAIL file=" << PathToUtf8(file)
      << " error=" << LastErrorText() << "\n";
    return false;
  }

  std::string oldHash;
  std::string newHash;

  /*std::cout << "HASH_OLD file=" << PathToUtf8(file) << "\n";

  if (!ComputeSHA256(file, oldHash))
    return false;

  std::cout << "COPY file=" << PathToUtf8(file) << "\n";

  if (!CopyFileByStream(file, tmp))
    return false;*/

  if (!CopyFileByStreamAndHash(file, tmp, oldHash))
    return false;

  if (!ComputeSHA256(tmp, newHash))
  {
    DeleteFileIfExists(tmp);
    return false;
  }

  if (oldHash != newHash)
  {
    std::cerr << "\r" << "HASH_MISMATCH file=" << PathToUtf8(file) << "\n";
    DeleteFileIfExists(tmp);
    return false;
  }

  // 替換前暫時移除唯讀屬性。
  if (!RemoveReadOnlyAttribute(file))
  {
    std::cerr << "\r" << "REMOVE_READONLY_FAIL file=" << PathToUtf8(file)
      << " error=" << LastErrorText() << "\n";

    DeleteFileIfExists(tmp);
    return false;
  }

  if (!MoveFileExW(
    file.c_str(),
    bak.c_str(),
    MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
  {
    std::cerr << "\r" << "MOVE_FILE_TO_BAK_FAIL file=" << PathToUtf8(file)
      << " error=" << LastErrorText() << "\n";

    RestoreAttributes(file, originalAttr);
    DeleteFileIfExists(tmp);
    return false;
  }

  if (!MoveFileExW(
    tmp.c_str(),
    file.c_str(),
    MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
  {
    std::cerr << "\r" << "MOVE_TMP_TO_FILE_FAIL file=" << PathToUtf8(file)
      << " error=" << LastErrorText() << "\n";

    // rollback
    MoveFileExW(
      bak.c_str(),
      file.c_str(),
      MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);

    RestoreAttributes(file, originalAttr);
    DeleteFileIfExists(tmp);
    return false;
  }

  // 還原時間與屬性。
  WriteFileTimes(file, creationTime, lastAccessTime, lastWriteTime);
  RestoreAttributes(file, originalAttr);

  // 刪除備份檔前，先移除 bak 的唯讀屬性。
  DeleteFileIfExists(bak);

  return true;
}

int RewriteFromList(const fs::path& listFile)
{
  std::ifstream in(listFile, std::ios::binary);

  if (!in)
  {
    std::cerr << "\r" << "Cannot open list file: "
      << PathToUtf8(listFile) << "\n";
    return 1;
  }

  std::cout << "TASK rewrite"
    << " listFile=" << PathToUtf8(listFile)
    << "\n";

  int okCount = 0;
  int failCount = 0;
  int skipCount = 0;

  std::string line;

  BeginFileProgress();

  while (std::getline(in, line))
  {
    line = TrimLineEnd(line);
    RemoveUtf8BomIfPresent(line);

    if (line.empty())
      continue;

    fs::path file;

    if (!ParseSlowListPath(line, file))
    {
      std::cerr << "\r" << "PARSE_LINE_FAIL line=" << line << "\n";
      skipCount++;
      IncrementFileProgress();
      continue;
    }

    if (!FileExists(file))
    {
      std::cerr << "\r" << "FILE_NOT_FOUND file=" << PathToUtf8(file) << "\n";
      skipCount++;
      IncrementFileProgress();
      continue;
    }

    if (SafeRewriteFile(file))
      okCount++;
    else
      failCount++;

    IncrementFileProgress();
  }

  EndFileProgress();

  std::cout << "REWRITE_DONE "
    << "ok=" << okCount
    << " fail=" << failCount
    << " skip=" << skipCount
    << "\n";

  return failCount == 0 ? 0 : 2;
}

// ============================================================
// main
// ============================================================

void PrintUsage()
{
  std::cout <<
    "Usage:\n"
    "  SsdFileRefresh.exe scan <root> <slow_files.txt>\n"
    "  SsdFileRefresh.exe pass2 <slow_files.txt>\n"
    "  SsdFileRefresh.exe rewrite <slow_files.txt>\n"
    "\n"
    "Example:\n"
    "  SsdFileRefresh.exe scan D:\\ slow_files.txt\n"
    "  SsdFileRefresh.exe pass2 slow_files.txt\n"
    "  SsdFileRefresh.exe rewrite slow_files.txt\n";
}

int wmain(int argc, wchar_t* argv[])
{
  InitConsoleUtf8();

  if (argc < 2)
  {
    PrintUsage();
    return 1;
  }

  std::wstring mode = argv[1];

  if (mode == L"scan")
  {
    if (argc < 4)
    {
      std::cerr << "\r" << "scan mode requires: <root> <slow_files.txt>\n";
      PrintUsage();
      return 1;
    }

    fs::path root = argv[2];
    fs::path outputList = argv[3];

    return ScanRoot(root, outputList);
  }

  if (mode == L"pass2")
  {
    if (argc < 3)
    {
      std::cerr << "\r" << "pass2 mode requires: <slow_files.txt>\n";
      PrintUsage();
      return 1;
    }

    fs::path listFile = argv[2];

    return Pass2FromList(listFile);
  }

  if (mode == L"rewrite")
  {
    if (argc < 3)
    {
      std::cerr << "\r" << "rewrite mode requires: <slow_files.txt>\n";
      PrintUsage();
      return 1;
    }

    fs::path listFile = argv[2];

    return RewriteFromList(listFile);
  }

  std::cerr << "\r" << "Unknown mode: " << ToUtf8(mode) << "\n";
  PrintUsage();
  return 1;
}
