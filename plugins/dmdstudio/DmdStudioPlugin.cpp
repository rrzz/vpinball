// license:GPLv3+
//
// DMD Studio plugin for Visual Pinball X 10.9
//
// A bridge between the DMD Studio designer page and a running table:
//
//  - Script object  CreateObject("DmdStudio.Studio")  for the studio table's script:
//       code = studio.Poll()            next VBScript snippet queued by the page ("" when none)
//       studio.Done errNumber, errDesc  result of the snippet returned by the last Poll
//       studio.Log  text                message for the page's log
//       studio.ReadFile(path)           whole text file ("" if missing): stands in for FileSystemObject,
//       studio.FileExists(path)         which the WASM build does not have
//       studio.Version                  plugin version string
//
//  - Display source  ctrl://DmdStudio/display  showing frames pushed by the page (sRGB888)
//
//  - Capture of the FlexDMD display, so the page sees the exact frame FlexDMD rendered
//
// Transport:
//  - WASM build (plugin compiled into VPX): exported C functions DmdStudio_* called by the page's JavaScript
//  - Desktop build (plugin-dmdstudio64.dll): HTTP server on 127.0.0.1 only (setting "Port", default 8797)
//       GET  /status                     {"plugin":"DmdStudio",...}
//       POST /run                        body = VBScript; waits up to 5 s; {"id":n,"done":true,"err":0,"desc":""}
//       GET  /capture                    raw sRGB888 FlexDMD frame, headers X-Width / X-Height / X-Frame
//       POST /frame?w=256&h=70           body = w*h*3 sRGB888 bytes for the display source
//       GET  /log                        log lines since the last call, text/plain

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#ifdef __EMSCRIPTEN__
#include <emscripten/emscripten.h>
#elif defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#endif

#include "plugins/MsgPlugin.h"
#include "plugins/VPXPlugin.h"
#include "plugins/ControllerPlugin.h"
#include "plugins/ScriptablePlugin.h"

#define DMDSTUDIO_VERSION "0.2.0"

namespace DmdStudio {

static const MsgPluginAPI* msgApi = nullptr;
static ScriptablePluginAPI* scriptApi = nullptr;
static uint32_t endpointId = 0;
static unsigned int getScriptApiMsgId = 0, getDisplaysMsgId = 0, displaysChangedMsgId = 0, prepareFrameMsgId = 0, gameEndMsgId = 0;

// ---- log ------------------------------------------------------------------------------------------------

static std::mutex logMutex;
static std::deque<std::string> logLines;

static void AddLog(const std::string& line)
{
   std::lock_guard<std::mutex> lock(logMutex);
   logLines.push_back(line);
   while (logLines.size() > 500)
      logLines.pop_front();
#ifdef __EMSCRIPTEN__
   printf("[DmdStudio] %s\n", line.c_str());
#endif
}

static std::string TakeLog()
{
   std::lock_guard<std::mutex> lock(logMutex);
   std::string out;
   for (const auto& l : logLines)
      out += l + '\n';
   logLines.clear();
   return out;
}

// ---- script jobs ----------------------------------------------------------------------------------------

struct Result { bool done = false; int err = 0; std::string desc; };
static std::mutex jobMutex;
static std::deque<std::pair<uint32_t, std::string>> jobs;
static std::map<uint32_t, Result> results;
static uint32_t nextJobId = 1, currentJobId = 0;
static std::atomic<uint32_t> polls { 0 };

static uint32_t QueueJob(const std::string& code)
{
   std::lock_guard<std::mutex> lock(jobMutex);
   const uint32_t id = nextJobId++;
   jobs.emplace_back(id, code);
   results[id] = Result {};
   while (results.size() > 256)
      results.erase(results.begin());
   return id;
}

static bool GetResult(uint32_t id, Result& r)
{
   std::lock_guard<std::mutex> lock(jobMutex);
   const auto it = results.find(id);
   if (it == results.end())
      return false;
   r = it->second;
   return true;
}

static std::string JsonEscape(const std::string& s)
{
   std::string o;
   for (const char c : s)
   {
      switch (c)
      {
      case '"': o += "\\\""; break;
      case '\\': o += "\\\\"; break;
      case '\n': o += "\\n"; break;
      case '\r': o += "\\r"; break;
      case '\t': o += "\\t"; break;
      default:
         if (static_cast<unsigned char>(c) < 0x20) { char b[8]; snprintf(b, sizeof(b), "\\u%04x", c); o += b; }
         else o += c;
      }
   }
   return o;
}

static std::string ResultJson(uint32_t id)
{
   Result r;
   if (!GetResult(id, r))
      return "{\"id\":" + std::to_string(id) + ",\"error\":\"unknown job\"}";
   return "{\"id\":" + std::to_string(id) + ",\"done\":" + (r.done ? "true" : "false") + ",\"err\":" + std::to_string(r.err) + ",\"desc\":\"" + JsonEscape(r.desc) + "\"}";
}

// ---- display source fed by the page ---------------------------------------------------------------------

static std::mutex frameMutex;
static unsigned int width = 256, height = 70;
static std::vector<uint8_t> front(256 * 70 * 3, 0);
static std::atomic<unsigned int> frameId { 0 };

static DisplayFrame MSGPIAPI GetRenderFrame(void*)
{
   std::lock_guard<std::mutex> lock(frameMutex);
   return DisplayFrame { frameId.load(), front.data() };
}

static void MSGPIAPI OnGetDisplays(const unsigned int, void*, void* msgData)
{
   auto* msg = static_cast<GetDisplaySrcMsg*>(msgData);
   if (msg->count < msg->maxEntryCount)
   {
      DisplaySrcId& e = msg->entries[msg->count];
      memset(&e, 0, sizeof(e));
      e.id.endpointId = endpointId;
      e.id.resId = 0;
      {
         std::lock_guard<std::mutex> lock(frameMutex);
         e.width = width;
         e.height = height;
      }
      e.hardware = CTLPI_DISPLAY_HARDWARE_UNKNOWN;
      e.frameFormat = CTLPI_DISPLAY_FORMAT_SRGB888;
      e.GetRenderFrame = GetRenderFrame;
   }
   msg->count++;
}

static void MSGPIAPI BroadcastDisplaysChanged(void*)
{
   if (msgApi)
      msgApi->BroadcastMsg(endpointId, displaysChangedMsgId, nullptr);
}

static bool PushFrame(const uint8_t* data, size_t size, unsigned int w, unsigned int h)
{
   if (w == 0 || h == 0 || w > 4096 || h > 4096 || size != static_cast<size_t>(w) * h * 3)
      return false;
   bool resized;
   {
      std::lock_guard<std::mutex> lock(frameMutex);
      resized = (w != width || h != height);
      width = w;
      height = h;
      front.assign(data, data + size);
      frameId++;
   }
   if (resized && msgApi)
      msgApi->RunOnMainThread(endpointId, 0.0, BroadcastDisplaysChanged, nullptr);
   return true;
}

// ---- FlexDMD capture ------------------------------------------------------------------------------------

static std::mutex capMutex;
static std::vector<uint8_t> capFrame;
static unsigned int capW = 0, capH = 0, capId = 0, capSeen = 0;
static std::atomic<int64_t> capWantedUntil { 0 };   // capture only while the page is reading

static int64_t NowMs()
{
   return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

static void WantCapture() { capWantedUntil = NowMs() + 3000; }

static inline uint8_t LinToSrgb(float v)
{
   v = v < 0.f ? 0.f : v > 1.f ? 1.f : v;
   const float s = v <= 0.0031308f ? v * 12.92f : 1.055f * powf(v, 1.f / 2.4f) - 0.055f;
   return static_cast<uint8_t>(s * 255.f + 0.5f);
}

static void MSGPIAPI OnPrepareFrame(const unsigned int, void*, void*)
{
   if (NowMs() > capWantedUntil.load())
      return;
   DisplaySrcId entries[16];
   GetDisplaySrcMsg msg { 16, 0, entries };
   msgApi->BroadcastMsg(endpointId, getDisplaysMsgId, &msg);
   const unsigned int flexEp = msgApi->GetPluginEndpoint("FlexDMD");
   const DisplaySrcId* src = nullptr;
   for (unsigned int i = 0; i < msg.count && i < 16; i++)
   {
      if (entries[i].id.endpointId == endpointId)
         continue;
      if (entries[i].id.endpointId == flexEp) { src = &entries[i]; break; }
      if (!src) src = &entries[i];
   }
   if (!src || !src->GetRenderFrame)
      return;
   const DisplayFrame f = src->GetRenderFrame(src->callContext);
   if (!f.frame)
      return;
   const unsigned int w = src->width, h = src->height, n = w * h;
   std::lock_guard<std::mutex> lock(capMutex);
   if (f.frameId == capSeen && capW == w && capH == h)
      return;
   capSeen = f.frameId;
   capW = w;
   capH = h;
   capFrame.resize(static_cast<size_t>(n) * 3);
   uint8_t* d = capFrame.data();
   switch (src->frameFormat)
   {
   case CTLPI_DISPLAY_FORMAT_SRGB888:
      memcpy(d, f.frame, static_cast<size_t>(n) * 3);
      break;
   case CTLPI_DISPLAY_FORMAT_SRGB565:
   {
      const uint16_t* s = static_cast<const uint16_t*>(f.frame);
      for (unsigned int i = 0; i < n; i++)
      {
         const uint16_t v = s[i];
         d[i * 3 + 0] = static_cast<uint8_t>(((v >> 11) & 31) * 255 / 31);
         d[i * 3 + 1] = static_cast<uint8_t>(((v >> 5) & 63) * 255 / 63);
         d[i * 3 + 2] = static_cast<uint8_t>((v & 31) * 255 / 31);
      }
      break;
   }
   case CTLPI_DISPLAY_FORMAT_LUM32F:
   {
      const float* s = static_cast<const float*>(f.frame);
      for (unsigned int i = 0; i < n; i++)
         d[i * 3 + 0] = d[i * 3 + 1] = d[i * 3 + 2] = LinToSrgb(s[i]);
      break;
   }
   default:
      memset(d, 0, static_cast<size_t>(n) * 3);
   }
   capId++;
}

// ---- script object ----------------------------------------------------------------------------------------

static void MSGPIAPI ReleaseString(ScriptString* s) { delete[] s->string; }

static void SetString(ScriptVariant* pRet, const std::string& v)
{
   char* s = new char[v.size() + 1];
   memcpy(s, v.c_str(), v.size() + 1);
   pRet->vString = { ReleaseString, s };
}

static std::string ArgString(const ScriptVariant* pArgs, int i) { return pArgs[i].vString.string ? pArgs[i].vString.string : ""; }

static void MSGPIAPI AddRef(void*, int, ScriptVariant*, ScriptVariant* pRet) { pRet->vUInt32 = 1; }
static void MSGPIAPI Release(void*, int, ScriptVariant*, ScriptVariant* pRet) { pRet->vUInt32 = 1; }

static void MSGPIAPI Poll(void*, int, ScriptVariant*, ScriptVariant* pRet)
{
   polls++;
   std::string code;
   {
      std::lock_guard<std::mutex> lock(jobMutex);
      if (!jobs.empty())
      {
         currentJobId = jobs.front().first;
         code = std::move(jobs.front().second);
         jobs.pop_front();
      }
   }
   SetString(pRet, code);
}

static void MSGPIAPI Done(void*, int, ScriptVariant* pArgs, ScriptVariant*)
{
   std::lock_guard<std::mutex> lock(jobMutex);
   auto it = results.find(currentJobId);
   if (it != results.end())
      it->second = Result { true, pArgs[0].vInt, ArgString(pArgs, 1) };
   if (pArgs[0].vInt != 0)
   {
      std::ostringstream ss;
      ss << "job " << currentJobId << " error " << pArgs[0].vInt << ": " << ArgString(pArgs, 1);
      // log outside the job lock is not required: separate mutex
      AddLog(ss.str());
   }
}

static void MSGPIAPI Log(void*, int, ScriptVariant* pArgs, ScriptVariant*) { AddLog(ArgString(pArgs, 0)); }

static void MSGPIAPI ReadFile(void*, int, ScriptVariant* pArgs, ScriptVariant* pRet)
{
   std::ifstream f(ArgString(pArgs, 0), std::ios::binary);
   std::ostringstream ss;
   if (f)
      ss << f.rdbuf();
   SetString(pRet, ss.str());
}

static void MSGPIAPI FileExists(void*, int, ScriptVariant* pArgs, ScriptVariant* pRet)
{
   std::ifstream f(ArgString(pArgs, 0), std::ios::binary);
   pRet->vBool = f.good() ? 1 : 0;
}

static void MSGPIAPI GetVersion(void*, int, ScriptVariant*, ScriptVariant* pRet) { SetString(pRet, DMDSTUDIO_VERSION); }

static void* MSGPIAPI CreateStudio() { static int dummy; return &dummy; }

static ScriptClassDef studioClass { { "DmdStudio" }, CreateStudio, 8,
   {
      { { "AddRef" },     { "uint32" },  0, {}, AddRef },
      { { "Release" },    { "uint32" },  0, {}, Release },
      { { "Poll" },       { "string" }, 0, {}, Poll },
      { { "Done" },       { "void" },   2, { { "int" }, { "string" } }, Done },
      { { "Log" },        { "void" },   1, { { "string" } }, Log },
      { { "ReadFile" },   { "string" }, 1, { { "string" } }, ReadFile },
      { { "FileExists" }, { "bool" },   1, { { "string" } }, FileExists },
      { { "Version" },    { "string" }, 0, {}, GetVersion },
   } };

static void MSGPIAPI OnGameEnd(const unsigned int, void*, void*)
{
   std::lock_guard<std::mutex> lock(jobMutex);
   for (auto& j : jobs)
      results[j.first] = Result { true, -1, "table stopped" };
   jobs.clear();
}

static std::string StatusJson()
{
   unsigned int w, h, cw, ch, cid;
   size_t queued;
   {
      std::lock_guard<std::mutex> lock(frameMutex);
      w = width; h = height;
   }
   {
      std::lock_guard<std::mutex> lock(capMutex);
      cw = capW; ch = capH; cid = capId;
   }
   {
      std::lock_guard<std::mutex> lock(jobMutex);
      queued = jobs.size();
   }
   char json[320];
   snprintf(json, sizeof(json),
      "{\"plugin\":\"DmdStudio\",\"version\":\"%s\",\"frames\":%u,\"w\":%u,\"h\":%u,\"polls\":%u,\"queued\":%u,\"capture\":{\"w\":%u,\"h\":%u,\"id\":%u}}",
      DMDSTUDIO_VERSION, frameId.load(), w, h, polls.load(), static_cast<unsigned int>(queued), cw, ch, cid);
   return json;
}

// ---- desktop transport: HTTP on 127.0.0.1 -----------------------------------------------------------------

#if !defined(__EMSCRIPTEN__) && defined(_WIN32)

static int port = 8797;
static std::atomic<bool> running { false };
static SOCKET listenSock = INVALID_SOCKET;
static std::thread serverThread;

static const char* kCors = "Access-Control-Allow-Origin: *\r\nAccess-Control-Allow-Methods: GET, POST, OPTIONS\r\n"
                           "Access-Control-Allow-Headers: Content-Type\r\nAccess-Control-Allow-Private-Network: true\r\n"
                           "Access-Control-Expose-Headers: X-Width, X-Height, X-Frame\r\n";

static bool SendAll(SOCKET s, const char* data, size_t len)
{
   while (len > 0)
   {
      const int n = send(s, data, static_cast<int>(len > 1 << 20 ? 1 << 20 : len), 0);
      if (n <= 0)
         return false;
      data += n;
      len -= n;
   }
   return true;
}

static bool Reply(SOCKET s, const char* status, const std::string& body, const char* type = "application/json", const std::string& extra = "")
{
   char head[768];
   const int n = snprintf(head, sizeof(head), "HTTP/1.1 %s\r\n%s%sContent-Type: %s\r\nContent-Length: %d\r\nConnection: keep-alive\r\n\r\n",
      status, kCors, extra.c_str(), type, static_cast<int>(body.size()));
   return SendAll(s, head, n) && SendAll(s, body.data(), body.size());
}

static unsigned int QueryInt(const std::string& path, const char* key, unsigned int def)
{
   const std::string k = std::string(key) + "=";
   const size_t p = path.find(k);
   if (p == std::string::npos)
      return def;
   return static_cast<unsigned int>(strtoul(path.c_str() + p + k.size(), nullptr, 10));
}

static void HandleConnection(SOCKET s)
{
   std::string buf;
   char chunk[65536];
   while (running)
   {
      size_t headerEnd;
      while ((headerEnd = buf.find("\r\n\r\n")) == std::string::npos)
      {
         const int n = recv(s, chunk, sizeof(chunk), 0);
         if (n <= 0 || buf.size() > 65536)
            return;
         buf.append(chunk, n);
      }
      const std::string header = buf.substr(0, headerEnd);
      buf.erase(0, headerEnd + 4);
      const size_t sp1 = header.find(' '), sp2 = header.find(' ', sp1 + 1);
      if (sp1 == std::string::npos || sp2 == std::string::npos)
         return;
      const std::string method = header.substr(0, sp1), path = header.substr(sp1 + 1, sp2 - sp1 - 1);
      size_t contentLength = 0;
      {
         std::string lower = header;
         for (char& c : lower)
            c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
         const size_t p = lower.find("content-length:");
         if (p != std::string::npos)
            contentLength = strtoul(lower.c_str() + p + 15, nullptr, 10);
      }
      if (contentLength > 4096u * 4096u * 3u)
         return;
      while (buf.size() < contentLength)
      {
         const int n = recv(s, chunk, sizeof(chunk), 0);
         if (n <= 0)
            return;
         buf.append(chunk, n);
      }
      const std::string body = buf.substr(0, contentLength);
      buf.erase(0, contentLength);

      bool ok;
      if (method == "OPTIONS")
         ok = Reply(s, "204 No Content", "");
      else if (method == "POST" && path.rfind("/frame", 0) == 0)
      {
         if (PushFrame(reinterpret_cast<const uint8_t*>(body.data()), body.size(), QueryInt(path, "w", 256), QueryInt(path, "h", 70)))
            ok = Reply(s, "200 OK", "{\"ok\":true}");
         else
            ok = Reply(s, "400 Bad Request", "{\"error\":\"body must be w*h*3 sRGB bytes\"}");
      }
      else if (method == "POST" && path.rfind("/run", 0) == 0)
      {
         const uint32_t id = QueueJob(body);
         const int64_t until = NowMs() + QueryInt(path, "wait", 5000);
         Result r;
         while (NowMs() < until && GetResult(id, r) && !r.done)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
         ok = Reply(s, "200 OK", ResultJson(id));
      }
      else if (method == "GET" && path.rfind("/result", 0) == 0)
         ok = Reply(s, "200 OK", ResultJson(QueryInt(path, "id", 0)));
      else if (method == "GET" && path.rfind("/capture", 0) == 0)
      {
         WantCapture();
         std::string data;
         unsigned int w, h, id;
         {
            std::lock_guard<std::mutex> lock(capMutex);
            data.assign(capFrame.begin(), capFrame.end());
            w = capW; h = capH; id = capId;
         }
         if (data.empty())
            ok = Reply(s, "503 Service Unavailable", "{\"error\":\"no FlexDMD frame yet (is the table running?)\"}");
         else
            ok = Reply(s, "200 OK", data, "application/octet-stream",
               "X-Width: " + std::to_string(w) + "\r\nX-Height: " + std::to_string(h) + "\r\nX-Frame: " + std::to_string(id) + "\r\n");
      }
      else if (method == "GET" && path.rfind("/log", 0) == 0)
         ok = Reply(s, "200 OK", TakeLog(), "text/plain; charset=utf-8");
      else if (method == "GET" && path.rfind("/status", 0) == 0)
         ok = Reply(s, "200 OK", StatusJson());
      else
         ok = Reply(s, "404 Not Found", "{\"error\":\"not found\"}");
      if (!ok)
         return;
   }
}

static void ServerLoop()
{
   while (running)
   {
      fd_set set;
      FD_ZERO(&set);
      FD_SET(listenSock, &set);
      timeval tv { 0, 200000 };
      if (select(0, &set, nullptr, nullptr, &tv) <= 0)
         continue;
      SOCKET client = accept(listenSock, nullptr, nullptr);
      if (client == INVALID_SOCKET)
         continue;
      DWORD timeout = 10000;
      setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
      int nodelay = 1;
      setsockopt(client, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));
      std::thread([client] {
         HandleConnection(client);
         closesocket(client);
      }).detach();
   }
}

static void StartTransport()
{
   WSADATA wsa;
   if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
      return;
   listenSock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
   if (listenSock == INVALID_SOCKET)
      return;
   sockaddr_in addr {};
   addr.sin_family = AF_INET;
   addr.sin_port = htons(static_cast<u_short>(port));
   addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);   // localhost only
   if (bind(listenSock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 || listen(listenSock, 8) != 0)
   {
      closesocket(listenSock);
      listenSock = INVALID_SOCKET;
      AddLog("could not listen on 127.0.0.1:" + std::to_string(port));
      return;
   }
   running = true;
   serverThread = std::thread(ServerLoop);
   AddLog("listening on 127.0.0.1:" + std::to_string(port));
}

static void StopTransport()
{
   running = false;
   if (serverThread.joinable())
      serverThread.join();
   if (listenSock != INVALID_SOCKET)
      closesocket(listenSock);
   listenSock = INVALID_SOCKET;
   WSACleanup();
}

static int MSGPIAPI GetPort() { return port; }
static void MSGPIAPI SetPort(int v) { port = v; }
static MsgSettingDef portSetting = { "Port", "Port", "Local port the DMD Studio page talks to (127.0.0.1 only)", 1, MSGPI_SETTING_TYPE_INT,
   { .intDef = { 1024, 65535, 8797, nullptr, GetPort, SetPort } } };

#else

static void StartTransport() { AddLog("DmdStudio " DMDSTUDIO_VERSION " ready (JavaScript bridge)"); }
static void StopTransport() { }

#endif

} // namespace DmdStudio

// ---- WASM transport: functions the page calls through Module._DmdStudio_* ----------------------------------

#ifdef __EMSCRIPTEN__
extern "C" {

static std::string g_jsReturn;   // backing store for returned strings, valid until the next call

EMSCRIPTEN_KEEPALIVE uint32_t DmdStudio_Run(const char* code) { return DmdStudio::QueueJob(code ? code : ""); }

EMSCRIPTEN_KEEPALIVE const char* DmdStudio_Result(uint32_t id) { g_jsReturn = DmdStudio::ResultJson(id); return g_jsReturn.c_str(); }

EMSCRIPTEN_KEEPALIVE const char* DmdStudio_Status() { g_jsReturn = DmdStudio::StatusJson(); return g_jsReturn.c_str(); }

EMSCRIPTEN_KEEPALIVE const char* DmdStudio_TakeLog() { g_jsReturn = DmdStudio::TakeLog(); return g_jsReturn.c_str(); }

EMSCRIPTEN_KEEPALIVE void* DmdStudio_Alloc(uint32_t size) { return malloc(size); }

EMSCRIPTEN_KEEPALIVE void DmdStudio_Free(void* p) { free(p); }

// Copies the last FlexDMD frame (sRGB888) to dst; returns (width << 16) | height, or 0 if no frame yet
EMSCRIPTEN_KEEPALIVE uint32_t DmdStudio_Capture(uint8_t* dst, uint32_t maxBytes)
{
   DmdStudio::WantCapture();
   std::lock_guard<std::mutex> lock(DmdStudio::capMutex);
   if (DmdStudio::capFrame.empty() || DmdStudio::capFrame.size() > maxBytes)
      return 0;
   memcpy(dst, DmdStudio::capFrame.data(), DmdStudio::capFrame.size());
   return (DmdStudio::capW << 16) | DmdStudio::capH;
}

EMSCRIPTEN_KEEPALIVE uint32_t DmdStudio_CaptureId() { std::lock_guard<std::mutex> lock(DmdStudio::capMutex); return DmdStudio::capId; }

EMSCRIPTEN_KEEPALIVE int DmdStudio_PushFrame(const uint8_t* src, uint32_t w, uint32_t h)
{
   return DmdStudio::PushFrame(src, static_cast<size_t>(w) * h * 3, w, h) ? 1 : 0;
}

}
#endif

// ---- plugin entry points ------------------------------------------------------------------------------------

using namespace DmdStudio;

#if defined(_WIN32) && !defined(__EMSCRIPTEN__)
#define DMDSTUDIO_ENTRY extern "C" __declspec(dllexport) void MSGPIAPI
#else
#define DMDSTUDIO_ENTRY MSGPI_EXPORT void MSGPIAPI
#endif

DMDSTUDIO_ENTRY DmdStudioPluginLoad(const uint32_t sessionId, const MsgPluginAPI* api)
{
   msgApi = api;
   endpointId = sessionId;
#if !defined(__EMSCRIPTEN__) && defined(_WIN32)
   msgApi->RegisterSetting(endpointId, &portSetting);
#endif
   getDisplaysMsgId = msgApi->GetMsgID(CTLPI_NAMESPACE, CTLPI_DISPLAY_GET_SRC_MSG);
   displaysChangedMsgId = msgApi->GetMsgID(CTLPI_NAMESPACE, CTLPI_DISPLAY_ON_SRC_CHG_MSG);
   prepareFrameMsgId = msgApi->GetMsgID(VPXPI_NAMESPACE, VPXPI_EVT_ON_PREPARE_FRAME);
   gameEndMsgId = msgApi->GetMsgID(VPXPI_NAMESPACE, VPXPI_EVT_ON_GAME_END);
   msgApi->SubscribeMsg(endpointId, getDisplaysMsgId, OnGetDisplays, nullptr);
   msgApi->SubscribeMsg(endpointId, prepareFrameMsgId, OnPrepareFrame, nullptr);
   msgApi->SubscribeMsg(endpointId, gameEndMsgId, OnGameEnd, nullptr);

   getScriptApiMsgId = msgApi->GetMsgID(SCRIPTPI_NAMESPACE, SCRIPTPI_MSG_GET_API);
   msgApi->BroadcastMsg(endpointId, getScriptApiMsgId, &scriptApi);
   if (scriptApi)
   {
      scriptApi->RegisterScriptClass(&studioClass);
      scriptApi->SubmitTypeLibrary(endpointId);
      scriptApi->SetCOMObjectOverride("DmdStudio.Studio", &studioClass);
   }
   else
      AddLog("scripting API not available: DmdStudio.Studio object disabled");

   StartTransport();
   msgApi->BroadcastMsg(endpointId, displaysChangedMsgId, nullptr);
}

DMDSTUDIO_ENTRY DmdStudioPluginUnload()
{
   StopTransport();
   if (scriptApi)
   {
      scriptApi->SetCOMObjectOverride("DmdStudio.Studio", nullptr);
      scriptApi->UnregisterScriptClass(&studioClass);
   }
   msgApi->UnsubscribeMsg(getDisplaysMsgId, OnGetDisplays, nullptr);
   msgApi->UnsubscribeMsg(prepareFrameMsgId, OnPrepareFrame, nullptr);
   msgApi->UnsubscribeMsg(gameEndMsgId, OnGameEnd, nullptr);
   msgApi->BroadcastMsg(endpointId, displaysChangedMsgId, nullptr);
   msgApi->FlushPendingCallbacks(endpointId);
   msgApi->ReleaseMsgID(getDisplaysMsgId);
   msgApi->ReleaseMsgID(displaysChangedMsgId);
   msgApi->ReleaseMsgID(prepareFrameMsgId);
   msgApi->ReleaseMsgID(gameEndMsgId);
   msgApi->ReleaseMsgID(getScriptApiMsgId);
   scriptApi = nullptr;
   msgApi = nullptr;
}
