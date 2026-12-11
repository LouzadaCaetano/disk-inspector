#include "scanner.h"
#include "csv.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <fstream>
#include <locale>
#include <mutex>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <vector>
#ifdef _WIN32
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <objbase.h>
using socket_t=SOCKET;
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
using socket_t=int;
#define INVALID_SOCKET (-1)
#define SOCKET_ERROR (-1)
#endif
namespace disk {
namespace fs = std::filesystem;
namespace {
std::mutex m; Result result; std::atomic_bool busy{false},cancelled{false}; std::atomic<std::uint64_t> progress{0},progressBytes{0},progressDirectories{0}; std::uint64_t scanGeneration=0; std::string state="idle",currentPath,localOrigin;
std::atomic_bool folderDialogOpen{false};
void closeSocket(socket_t s){
#ifdef _WIN32
 closesocket(s);
#else
 close(s);
#endif
}
std::string esc(const std::string& s){std::string o;for(unsigned char c:s){switch(c){case '"':o+="\\\"";break;case '\\':o+="\\\\";break;case '\n':o+="\\n";break;case '\r':o+="\\r";break;case '\t':o+="\\t";break;default:if(c>=32)o+=char(c);}}return o;}
std::string jsonItems(const std::string& parent,std::size_t offset,std::size_t limit){std::ostringstream o;std::vector<Item> rows;std::uint64_t total=0;{std::lock_guard<std::mutex> l(m);for(const auto& x:result.items)if(x.path.parent_path()==fs::u8path(parent))rows.push_back(x);}
 std::sort(rows.begin(),rows.end(),[](const Item&a,const Item&b){if(a.directory!=b.directory)return a.directory>b.directory;return a.bytes>b.bytes;});for(const auto& x:rows)total+=x.bytes;const auto end=std::min(rows.size(),offset+limit);o<<"{\"items\":[";for(std::size_t i=std::min(offset,rows.size());i<end;++i){const auto& x=rows[i];if(i>offset)o<<',';o<<"{\"name\":\""<<esc(utf8(x.path.filename()))<<"\",\"path\":\""<<esc(utf8(x.path))<<"\",\"directory\":"<<(x.directory?"true":"false")<<",\"bytes\":"<<x.bytes<<",\"files\":"<<x.files<<'}';}o<<"],\"totalBytes\":"<<total<<",\"totalItems\":"<<rows.size()<<",\"offset\":"<<offset<<'}';return o.str();}
std::string decode(std::string s){std::string o;for(size_t i=0;i<s.size();++i){if(s[i]=='%'&&i+2<s.size()){try{o+=char(std::stoi(s.substr(i+1,2),nullptr,16));i+=2;}catch(...){o+=s[i];}}else if(s[i]=='+')o+=' ';else o+=s[i];}return o;}
std::string jsonString(const std::string& value);
std::string queryValue(const std::string& query,const std::string& key){std::size_t start=0;while(start<=query.size()){auto end=query.find('&',start);auto part=query.substr(start,end==std::string::npos?std::string::npos:end-start);auto equal=part.find('=');if(equal!=std::string::npos&&part.substr(0,equal)==key)return decode(part.substr(equal+1));if(end==std::string::npos)break;start=end+1;}return {};}
const char* skipReasonName(SkipReason reason){switch(reason){case SkipReason::PermissionDenied:return "permission_denied";case SkipReason::ReparsePoint:return "reparse_point";case SkipReason::FileNotFound:return "file_not_found";case SkipReason::NotDirectory:return "not_a_directory";case SkipReason::MetadataError:return "metadata_error";case SkipReason::FileSizeError:return "file_size_error";case SkipReason::DirectoryReadError:return "directory_read_error";default:return "other";}}
std::string jsonSkipped(const Result& r,std::uint64_t generation,const std::string& scanState,const std::string& category,const std::string& search,std::size_t offset,std::size_t limit){
 std::vector<const SkippedEntry*> matching;matching.reserve(r.skippedEntries.size());
 for(const auto& entry:r.skippedEntries){const bool categoryMatches=category.empty()||category=="all"||(category=="errors"&&entry.category==SkipCategory::Error)||(category=="intentional"&&entry.category==SkipCategory::Intentional);const auto path=utf8(entry.path);if(categoryMatches&&(search.empty()||path.find(search)!=std::string::npos))matching.push_back(&entry);}
 const auto start=std::min(offset,matching.size()),end=start+std::min(limit,matching.size()-start);std::ostringstream out;
 out<<"{\"generation\":"<<generation<<",\"state\":\""<<esc(scanState)<<"\",\"total\":"<<r.skipped<<",\"errors\":"<<r.skippedErrors<<",\"intentional\":"<<r.skippedIntentional<<",\"stored\":"<<r.skippedEntries.size()<<",\"notStored\":"<<r.skippedNotStored<<",\"complete\":"<<(r.skippedNotStored==0?"true":"false")<<",\"matchingStored\":"<<matching.size()<<",\"offset\":"<<start<<",\"limit\":"<<limit<<",\"items\":[";
 for(std::size_t i=start;i<end;++i){const auto& entry=*matching[i];if(i>start)out<<',';const auto occurredAt=std::chrono::duration_cast<std::chrono::milliseconds>(entry.occurredAt.time_since_epoch()).count();out<<"{\"path\":"<<jsonString(utf8(entry.path))<<",\"name\":"<<jsonString(utf8(entry.path.filename()))<<",\"type\":\""<<(entry.category==SkipCategory::Error?"error":"intentional")<<"\",\"reason\":\""<<skipReasonName(entry.reason)<<"\",\"message\":"<<jsonString(entry.message)<<",\"errorCode\":";if(entry.errorCode)out<<entry.errorCode;else out<<"null";out<<",\"occurredAt\":"<<occurredAt<<'}';}
 out<<"]}";return out.str();
}
std::string bodyPath(const std::string& b){auto p=b.find("\"path\"");if(p==std::string::npos)return {};p=b.find(':',p);p=b.find('"',p);if(p==std::string::npos)return {};std::string out;for(++p;p<b.size();++p){if(b[p]=='"')return out;if(b[p]=='\\'&&p+1<b.size()){char c=b[++p];switch(c){case 'n':out+='\n';break;case 'r':out+='\r';break;case 't':out+='\t';break;default:out+=c;} }else out+=b[p];}return {};}
std::string jsonString(const std::string& value){return "\""+esc(value)+"\"";}
#ifdef _WIN32
std::string selectNativeFolder(){
 DWORD session=0;if(!ProcessIdToSessionId(GetCurrentProcessId(),&session)||session==0)return "{\"error\":\"A seleção de pasta exige uma sessão interativa do Windows\"}";
 HWINSTA station=GetProcessWindowStation();USEROBJECTFLAGS stationFlags{};DWORD needed=0;if(!station||!GetUserObjectInformationW(station,UOI_FLAGS,&stationFlags,sizeof(stationFlags),&needed)||(stationFlags.dwFlags&WSF_VISIBLE)==0)return "{\"error\":\"A seleção de pasta exige uma sessão interativa do Windows\"}";
 const HRESULT initialized=CoInitializeEx(nullptr,COINIT_APARTMENTTHREADED|COINIT_DISABLE_OLE1DDE);if(FAILED(initialized))return "{\"error\":\"Não foi possível inicializar o seletor de pastas do Windows\"}";
 IFileOpenDialog* dialog=nullptr;HRESULT hr=CoCreateInstance(CLSID_FileOpenDialog,nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&dialog));
 if(FAILED(hr)){CoUninitialize();return "{\"error\":\"Não foi possível abrir o seletor nativo de pastas\"}";}
 FILEOPENDIALOGOPTIONS options{};hr=dialog->GetOptions(&options);if(SUCCEEDED(hr))hr=dialog->SetOptions(static_cast<FILEOPENDIALOGOPTIONS>(options|FOS_PICKFOLDERS|FOS_FORCEFILESYSTEM|FOS_PATHMUSTEXIST));
 if(SUCCEEDED(hr)){HWND owner=GetForegroundWindow();if(owner&&!IsWindow(owner))owner=nullptr;hr=dialog->Show(owner);}
 if(hr==HRESULT_FROM_WIN32(ERROR_CANCELLED)){dialog->Release();CoUninitialize();return "{\"cancelled\":true}";}
 if(FAILED(hr)){dialog->Release();CoUninitialize();return "{\"error\":\"O seletor nativo de pastas falhou\"}";}
 IShellItem* item=nullptr;hr=dialog->GetResult(&item);dialog->Release();if(FAILED(hr)||!item){if(item)item->Release();CoUninitialize();return "{\"error\":\"Não foi possível obter o caminho da pasta selecionada\"}";}
 PWSTR widePath=nullptr;hr=item->GetDisplayName(SIGDN_FILESYSPATH,&widePath);item->Release();if(FAILED(hr)||!widePath){if(widePath)CoTaskMemFree(widePath);CoUninitialize();return "{\"error\":\"Não foi possível obter o caminho da pasta selecionada\"}";}
 const int bytes=WideCharToMultiByte(CP_UTF8,WC_ERR_INVALID_CHARS,widePath,-1,nullptr,0,nullptr,nullptr);std::string path;if(bytes>1){path.resize(static_cast<std::size_t>(bytes));if(WideCharToMultiByte(CP_UTF8,WC_ERR_INVALID_CHARS,widePath,-1,path.data(),bytes,nullptr,nullptr)>0)path.resize(static_cast<std::size_t>(bytes-1));else path.clear();}CoTaskMemFree(widePath);CoUninitialize();if(path.empty())return "{\"error\":\"Não foi possível converter o caminho da pasta selecionada\"}";return "{\"cancelled\":false,\"path\":"+jsonString(path)+"}";
}
#endif
std::string response(const std::string& body,int code=200,const char* type="application/json"){std::ostringstream o;o<<"HTTP/1.1 "<<code<<(code==200?" OK":" Bad Request")<<"\r\nContent-Type: "<<type<<"; charset=utf-8\r\nAccess-Control-Allow-Origin: http://127.0.0.1:5173\r\nVary: Origin\r\nX-Content-Type-Options: nosniff\r\nContent-Length: "<<body.size()<<"\r\nConnection: close\r\n\r\n"<<body;return o.str();}
std::string mime(const fs::path& p){auto e=p.extension().string();if(e==".html")return "text/html";if(e==".js")return "text/javascript";if(e==".css")return "text/css";if(e==".svg")return "image/svg+xml";if(e==".png")return "image/png";if(e==".ico")return "image/x-icon";return "application/octet-stream";}
bool sendAll(socket_t socket,const std::string& data){std::size_t sent=0;while(sent<data.size()){const int n=send(socket,data.data()+sent,static_cast<int>(std::min<std::size_t>(data.size()-sent,65536)),0);if(n<=0)return false;sent+=static_cast<std::size_t>(n);}return true;}
class CsvStream { socket_t socket_; std::string buffer_; bool good_=true; public: explicit CsvStream(socket_t socket):socket_(socket){buffer_.assign("\xEF\xBB\xBF",3);} bool good()const{return good_;} void raw(const std::string& s){if(!good_)return;buffer_+=s;if(buffer_.size()>=65536)flush();} void flush(){if(!good_||buffer_.empty())return;std::ostringstream head;head<<std::hex<<buffer_.size()<<"\r\n";good_=sendAll(socket_,head.str())&&sendAll(socket_,buffer_)&&sendAll(socket_,"\r\n");buffer_.clear();} void finish(){flush();if(good_)good_=sendAll(socket_,"0\r\n\r\n");} };
std::string csvCell(const std::string& value){return csv::quote(value);}
void csvRow(CsvStream& csv,std::initializer_list<std::string> fields){bool first=true;for(const auto& field:fields){if(!first)csv.raw(",");first=false;csv.raw(field);}csv.raw("\r\n");}
std::string csvNumber(std::uint64_t value){return std::to_string(value);}
std::string csvPercent(std::uint64_t value,std::uint64_t total){std::ostringstream out;out.imbue(std::locale::classic());out<<std::fixed<<std::setprecision(2)<<(total?static_cast<long double>(value)*100.0L/static_cast<long double>(total):0.0L)<<"%";return csvCell(out.str());}
std::string csvFormatted(std::uint64_t bytes){static constexpr const char* units[]={"B","KiB","MiB","GiB","TiB"};long double value=static_cast<long double>(bytes);std::size_t unit=0;while(value>=1024.0L&&unit<4){value/=1024.0L;++unit;}std::ostringstream out;out.imbue(std::locale::classic());out<<std::fixed<<std::setprecision(unit?2:0)<<value<<' '<<units[unit];return csvCell(out.str());}
std::string csvType(bool directory){return csvCell(directory?"directory":"file");}
std::size_t pathDepth(const fs::path& root,const fs::path& path){const auto relative=path.lexically_relative(root);return static_cast<std::size_t>(std::distance(relative.begin(),relative.end()));}
const char* reasonLabel(SkipReason reason){switch(reason){case SkipReason::PermissionDenied:return "permission_denied";case SkipReason::ReparsePoint:return "reparse_point";case SkipReason::FileNotFound:return "file_not_found";case SkipReason::NotDirectory:return "not_a_directory";case SkipReason::MetadataError:return "metadata_error";case SkipReason::FileSizeError:return "file_size_error";case SkipReason::DirectoryReadError:return "directory_read_error";default:return "other";}}
std::string csvTime(std::chrono::system_clock::time_point point){const auto time=std::chrono::system_clock::to_time_t(point);std::tm tm{};
#ifdef _WIN32
 gmtime_s(&tm,&time);
#else
 gmtime_r(&time,&tm);
#endif
 std::ostringstream out;out.imbue(std::locale::classic());out<<std::put_time(&tm,"%Y-%m-%dT%H:%M:%SZ");return csvCell(out.str());}
void streamCsv(socket_t socket,const Result& r,const std::string& mode,const fs::path& parent){std::ostringstream headers;headers<<"HTTP/1.1 200 OK\r\nContent-Type: text/csv; charset=utf-8\r\nContent-Disposition: attachment; filename=\"disk-inspector-"<<mode<<".csv\"\r\nTransfer-Encoding: chunked\r\nAccess-Control-Allow-Origin: http://127.0.0.1:5173\r\nVary: Origin\r\nX-Content-Type-Options: nosniff\r\nConnection: close\r\n\r\n";if(!sendAll(socket,headers.str()))return;CsvStream csv(socket);
 if(mode=="summary"){std::uint64_t total=r.bytes;for(const auto& item:r.items)if(item.directory&&item.path==parent){total=item.bytes;break;}std::unordered_map<std::string,std::uint64_t> subfolderCounts;for(const auto& item:r.items)if(item.directory&&item.path.parent_path()==parent)subfolderCounts.emplace(utf8(item.path),0);if(!subfolderCounts.empty())for(const auto& item:r.items)if(item.directory){const auto found=subfolderCounts.find(utf8(item.path.parent_path()));if(found!=subfolderCounts.end())++found->second;}csvRow(csv,{csvCell("name"),csvCell("path"),csvCell("type"),csvCell("bytes"),csvCell("formatted_size"),csvCell("percent_of_folder"),csvCell("files"),csvCell("subfolders")});for(const auto& item:r.items){if(!csv.good())return;if(item.path.parent_path()!=parent)continue;const auto found=subfolderCounts.find(utf8(item.path));const auto subfolders=item.directory&&found!=subfolderCounts.end()?found->second:0;csvRow(csv,{csvCell(utf8(item.path.filename())),csvCell(utf8(item.path)),csvType(item.directory),csvNumber(item.bytes),csvFormatted(item.bytes),csvPercent(item.bytes,total),csvNumber(item.directory?item.files:1),csvNumber(subfolders)});}}
 else if(mode=="full"){csvRow(csv,{csvCell("name"),csvCell("path"),csvCell("type"),csvCell("parent"),csvCell("depth"),csvCell("bytes"),csvCell("formatted_size"),csvCell("percent_of_root"),csvCell("files")});const auto rootName=r.root.filename();csvRow(csv,{csvCell(utf8(rootName.empty()?r.root:rootName)),csvCell(utf8(r.root)),csvType(true),csvCell(""),"0",csvNumber(r.bytes),csvFormatted(r.bytes),csvPercent(r.bytes,r.bytes),csvNumber(r.files)});for(const auto& item:r.items){if(!csv.good())return;csvRow(csv,{csvCell(utf8(item.path.filename())),csvCell(utf8(item.path)),csvType(item.directory),csvCell(utf8(item.path.parent_path())),csvNumber(pathDepth(r.root,item.path)),csvNumber(item.bytes),csvFormatted(item.bytes),csvPercent(item.bytes,r.bytes),csvNumber(item.files)});}}
 else {csvRow(csv,{csvCell("path"),csvCell("name"),csvCell("category"),csvCell("reason"),csvCell("message"),csvCell("error_code"),csvCell("occurred_at_utc")});for(const auto& item:r.skippedEntries){if(!csv.good())return;csvRow(csv,{csvCell(utf8(item.path)),csvCell(utf8(item.path.filename())),csvCell(item.category==SkipCategory::Error?"error":"intentional"),csvCell(reasonLabel(item.reason)),csvCell(item.message),item.errorCode?std::to_string(item.errorCode):"",csvTime(item.occurredAt)});}}
 csv.finish();}
}
int runServer(unsigned short port,bool openBrowser){
#ifdef _WIN32
 WSADATA wd{};if(WSAStartup(MAKEWORD(2,2),&wd))return 1;
#endif
 socket_t server=socket(AF_INET,SOCK_STREAM,IPPROTO_TCP);if(server==INVALID_SOCKET)return 1;int reuse=1;setsockopt(server,SOL_SOCKET,SO_REUSEADDR,reinterpret_cast<const char*>(&reuse),sizeof(reuse));sockaddr_in addr{};addr.sin_family=AF_INET;addr.sin_port=htons(port);addr.sin_addr.s_addr=htonl(INADDR_LOOPBACK);if(bind(server,reinterpret_cast<sockaddr*>(&addr),sizeof(addr))==SOCKET_ERROR||listen(server,16)==SOCKET_ERROR){closeSocket(server);return 1;}std::string site="http://127.0.0.1:"+std::to_string(port);localOrigin=site;std::cout<<"Disk Inspector em "<<site<<"\n";
#ifdef _WIN32
 if(openBrowser)ShellExecuteA(nullptr,"open",site.c_str(),nullptr,nullptr,SW_SHOWNORMAL);
#endif
 for(;;){socket_t client=accept(server,nullptr,nullptr);if(client==INVALID_SOCKET)continue;std::thread([client,port]{char buf[8192];std::string req;std::size_t expected=std::string::npos;for(;;){int n=recv(client,buf,sizeof(buf),0);if(n<=0){closeSocket(client);return;}req.append(buf,n);auto split=req.find("\r\n\r\n");if(split!=std::string::npos){if(expected==std::string::npos){auto cl=req.find("\r\nContent-Length:");if(cl!=std::string::npos){auto end=req.find("\r\n",cl+2);try{expected=std::stoull(req.substr(cl+17,end-cl-17));}catch(...){expected=0;}}else expected=0;}if(req.size()>=split+4+expected)break;}if(req.size()>65535){closeSocket(client);return;}}auto h=req.find("\r\n\r\n");std::string head=req.substr(0,h),body=h==std::string::npos?"":req.substr(h+4);if(h==std::string::npos||req.size()>65535){auto packet=response("{\"error\":\"requisição muito grande ou inválida\"}",400);send(client,packet.data(),static_cast<int>(packet.size()),0);closeSocket(client);return;}auto firstSpace=head.find(' ');auto secondSpace=head.find(' ',firstSpace+1);std::string method=head.substr(0,firstSpace),url=head.substr(firstSpace+1,secondSpace-firstSpace-1);auto q=url.find('?');std::string path=url.substr(0,q),query=q==std::string::npos?"":url.substr(q+1);auto host=head.find("\r\nHost:");if(host!=std::string::npos){auto val=head.substr(host+7);val=val.substr(0,val.find("\r\n"));if(val!=" 127.0.0.1:"+std::to_string(port)&&val!=" localhost:"+std::to_string(port)){auto packet=response("{\"error\":\"host não permitido\"}",403);send(client,packet.data(),static_cast<int>(packet.size()),0);closeSocket(client);return;}}auto origin=head.find("\r\nOrigin:");if(origin!=std::string::npos){auto val=head.substr(origin+9);val=val.substr(0,val.find("\r\n"));if(val!=" http://127.0.0.1:5173"&&val!=" http://localhost:5173"&&val!=" "+localOrigin){auto packet=response("{\"error\":\"origem não permitida\"}",403);send(client,packet.data(),static_cast<int>(packet.size()),0);closeSocket(client);return;}}
 std::string out="{}";int code=200;
 if(method=="GET"&&path=="/api/status"){std::lock_guard<std::mutex> l(m);std::ostringstream o;o<<"{\"state\":\""<<state<<"\",\"files\":"<<progress.load()<<",\"directories\":"<<(busy.load()?progressDirectories.load():result.directories)<<",\"bytes\":"<<(busy.load()?progressBytes.load():result.bytes)<<",\"skipped\":"<<result.skipped<<",\"itemCount\":"<<result.items.size()<<",\"skippedNotStored\":"<<result.skippedNotStored<<",\"root\":\""<<esc(busy.load()?currentPath:utf8(result.root))<<"\"}";out=o.str();}
 else if(method=="GET"&&path=="/api/drives"){std::ostringstream o;o<<"{\"drives\":[";
#ifdef _WIN32
 DWORD mask=GetLogicalDrives();bool comma=false;for(int i=0;i<26;++i)if(mask&(1u<<i)){char d[4]={char('A'+i),':','\\',0};ULARGE_INTEGER free{},total{};GetDiskFreeSpaceExW(fs::path(d).c_str(),nullptr,&total,&free);{if(comma)o<<',';comma=true;o<<"{\"path\":\""<<esc(d)<<"\",\"total\":"<<total.QuadPart<<",\"free\":"<<free.QuadPart<<'}';}}
#endif
 o<<"]}";out=o.str();}
 else if(method=="POST"&&path=="/api/select-folder"){
  std::string hostValue=host==std::string::npos?"":head.substr(host+7),originValue=origin==std::string::npos?"":head.substr(origin+9);hostValue=hostValue.substr(0,hostValue.find("\r\n"));originValue=originValue.substr(0,originValue.find("\r\n"));
  const bool trustedHost=hostValue==" 127.0.0.1:"+std::to_string(port)||hostValue==" localhost:"+std::to_string(port);
  const bool trustedOrigin=originValue==" http://127.0.0.1:5173"||originValue==" http://localhost:5173"||originValue==" "+localOrigin;
  if(!trustedHost||!trustedOrigin){code=403;out="{\"error\":\"A seleção de pasta só pode ser solicitada pela interface local\"}";}
  else if(folderDialogOpen.exchange(true)){code=409;out="{\"error\":\"Já existe um seletor de pasta aberto\"}";}
  else{struct DialogLock{~DialogLock(){folderDialogOpen=false;}} guard;
#ifdef _WIN32
   try{out=selectNativeFolder();if(out.find("\"error\"")!=std::string::npos)code=500;}catch(...){code=500;out="{\"error\":\"O seletor nativo de pastas falhou inesperadamente\"}";}
#else
   code=501;out="{\"error\":\"O seletor nativo de pastas está disponível somente no Windows\"}";
#endif
  }
 }
 else if(method=="GET"&&path=="/api/skipped") {auto category=queryValue(query,"category"),search=queryValue(query,"q");if(!category.empty()&&category!="all"&&category!="errors"&&category!="intentional"){code=400;out="{\"error\":\"Filtro de ocorrências inválido\"}";}else{auto number=[&](const std::string& key,std::size_t fallback){try{return static_cast<std::size_t>(std::stoull(queryValue(query,key)));}catch(...){return fallback;}};const auto offset=number("offset",0),limit=std::min<std::size_t>(number("limit",50),200);std::lock_guard<std::mutex> l(m);out=jsonSkipped(result,scanGeneration,state,category,search,offset,limit);}}
 else if(method=="POST"&&path=="/api/scan"){auto root=bodyPath(body);std::error_code e;if(root.empty()||!fs::is_directory(fs::u8path(root),e)){code=400;out="{\"error\":\"Selecione uma pasta acessível\"}";}else if(busy.exchange(true)){code=409;out="{\"error\":\"Já existe uma análise em andamento\"}";}else{cancelled=false;progress=0;progressBytes=0;progressDirectories=0;{std::lock_guard<std::mutex> l(m);state="scanning";result={};currentPath=root;++scanGeneration;}std::thread([root]{auto r=scan(fs::u8path(root),&cancelled,&progress,&progressBytes,&progressDirectories);{std::lock_guard<std::mutex> l(m);result=std::move(r);state=result.cancelled?"cancelled":"complete";}busy=false;}).detach();out="{\"accepted\":true}";}}
 else if(method=="POST"&&path=="/api/cancel"){cancelled=true;out="{\"cancelling\":true}";}
 else if(method=="GET"&&path=="/api/items"){auto k=query.find("path=");auto param=[&](const std::string& name,std::size_t def){auto i=query.find(name+"=");if(i==std::string::npos)return def;try{return static_cast<std::size_t>(std::stoull(query.substr(i+name.size()+1)));}catch(...){return def;}};out=k==std::string::npos?"{\"items\":[]}":jsonItems(decode(query.substr(k+5,query.find('&',k)==std::string::npos?std::string::npos:query.find('&',k)-k-5)),param("offset",0),std::min<std::size_t>(param("limit",200),500));}
 else if(method=="GET"&&path=="/api/export-info"){auto mode=queryValue(query,"mode");if(mode!="summary"&&mode!="full"&&mode!="skipped"){code=400;out="{\"error\":\"Modo de exportaÃ§Ã£o invÃ¡lido\"}";}else{std::lock_guard<std::mutex> l(m);if(state!="complete"&&state!="cancelled"){code=409;out="{\"error\":\"NÃ£o hÃ¡ uma anÃ¡lise concluÃ­da para exportar\"}";}else{std::size_t records=0;if(mode=="full")records=result.items.size()+1;else if(mode=="skipped")records=result.skippedEntries.size();else{auto parentText=queryValue(query,"path");auto parent=parentText.empty()?result.root:fs::u8path(parentText);bool valid=parent==result.root;for(const auto& item:result.items)if(item.directory&&item.path==parent)valid=true;if(!valid){code=400;out="{\"error\":\"A pasta selecionada nÃ£o pertence Ã  anÃ¡lise atual\"}";}else for(const auto& item:result.items)if(item.path.parent_path()==parent)++records;}if(code==200){const auto rowCount=records+1;std::ostringstream info;info<<"{\"records\":"<<records<<",\"excelLimit\":1048576,\"excelLimitExceeded\":"<<(rowCount>1048576?"true":"false")<<",\"skippedNotStored\":"<<result.skippedNotStored<<",\"generation\":"<<scanGeneration<<"}";out=info.str();}}}}
 else if(method=="GET"&&path=="/api/export.csv"){auto mode=queryValue(query,"mode");if(mode.empty())mode="full";if(mode!="summary"&&mode!="full"&&mode!="skipped"){out=response("{\"error\":\"Modo de exportaÃ§Ã£o invÃ¡lido\"}",400);sendAll(client,out);closeSocket(client);return;}std::lock_guard<std::mutex> l(m);if(state!="complete"&&state!="cancelled"){out=response("{\"error\":\"NÃ£o hÃ¡ uma anÃ¡lise concluÃ­da para exportar\"}",409);sendAll(client,out);closeSocket(client);return;}fs::path parent;if(mode=="summary"){auto requested=queryValue(query,"path");parent=requested.empty()?result.root:fs::u8path(requested);if(parent!=result.root){const auto found=std::find_if(result.items.begin(),result.items.end(),[&](const Item& item){return item.directory&&item.path==parent;});if(found==result.items.end()){out=response("{\"error\":\"A pasta selecionada nÃ£o pertence Ã  anÃ¡lise atual\"}",400);sendAll(client,out);closeSocket(client);return;}}}streamCsv(client,result,mode,parent);closeSocket(client);return;}
 else if(method=="GET"&&path.rfind("/api/",0)!=0){std::string relative=path=="/"?"index.html":decode(path.substr(1));fs::path asset=fs::u8path(DISK_INSPECTOR_WEB_DIR)/fs::u8path(relative);bool safe=true;for(const auto& part:fs::u8path(relative))if(part=="..")safe=false;std::ifstream file(asset,std::ios::binary);if(safe&&file){std::ostringstream data;data<<file.rdbuf();out=response(data.str(),200,mime(asset).c_str());send(client,out.data(),static_cast<int>(out.size()),0);closeSocket(client);return;}code=404;out="Not found";}
 else {code=404;out="{\"error\":\"não encontrado\"}";}auto packet=response(out,code);send(client,packet.data(),static_cast<int>(packet.size()),0);closeSocket(client);}).detach();}
}
}







