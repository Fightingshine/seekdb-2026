/* Copyright (c) 2026 OceanBase. Licensed under the Apache License, Version 2.0. */
#define USING_LOG_PREFIX SQL_ENG
#include "sql/engine/basic/file_sql.h"
#include "sql/engine/basic/file_sql_parquet.h"
#include "sql/parser/parse_node.h"
#include "sql/resolver/expr/ob_raw_expr.h"
#include "sql/resolver/dml/ob_select_stmt.h"
#include "sql/session/ob_sql_session_info.h"
#include "sql/engine/ob_exec_context.h"
#include "common/timezone/ob_time_convert.h"
#include "lib/charset/ob_charset.h"
#include "lib/utility/ob_macro_utils.h"
#include "share/system_variable/ob_sys_var_class_type.h"
#include "rapidjson/document.h"
#include "rapidjson/stringbuffer.h"
#include "rapidjson/writer.h"
#include <algorithm>
#include <cerrno>
#include <cmath>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <glob.h>
#include <unistd.h>
#include <set>
#include <atomic>

namespace oceanbase { namespace sql { namespace file_sql {
using namespace common;
namespace {
const char MAGIC[] = "\001SEEKDB_FILE_SQL:";
int error(const char *message)
{
  LOG_USER_ERROR(OB_NOT_SUPPORTED, message);
  return OB_NOT_SUPPORTED;
}
int record_error(const Config &config,int64_t line,const char *message)
{
  char detail[PATH_MAX+256];
  snprintf(detail,sizeof(detail),"File SQL %s, record starting at line %lld: %s",config.path.c_str(),static_cast<long long>(line),message);
  return error(detail);
}
std::string lower(std::string s)
{
  for (char &c : s) { if (c >= 'A' && c <= 'Z') c += 'a' - 'A'; }
  return s;
}
int64_t stamp(const timespec &s) { return s.tv_sec * 1000000000LL + s.tv_nsec; }
void identity(const struct stat &s, Config &c)
{
  c.device = s.st_dev; c.inode = s.st_ino; c.size = s.st_size;
  c.mtime = stamp(s.st_mtim); c.ctime = stamp(s.st_ctim);
}
bool same(const struct stat &s, const Config &c)
{
  return c.device == static_cast<uint64_t>(s.st_dev) && c.inode == s.st_ino
      && c.size == s.st_size && c.mtime == stamp(s.st_mtim) && c.ctime == stamp(s.st_ctim);
}
bool contains(const std::string &root, const std::string &path)
{
  return root == "/" || path == root || (path.size() > root.size()
      && path.compare(0, root.size(), root) == 0 && path[root.size()] == '/');
}
bool utf8(const std::string &s)
{
  int64_t valid = 0;
  return OB_SUCCESS == ObCharset::well_formed_len(CS_TYPE_UTF8MB4_BIN, s.data(), s.size(), valid)
      && valid == static_cast<int64_t>(s.size());
}
bool integer(const std::string &s, int64_t &v)
{
  if (s.empty()) return false;
  size_t i = s[0] == '-' || s[0] == '+' ? 1 : 0;
  if (i == s.size()) return false;
  for (; i < s.size(); ++i) if (s[i] < '0' || s[i] > '9') return false;
  char *end = nullptr; errno = 0;
  const long long n = strtoll(s.c_str(), &end, 10);
  v = n;
  return errno != ERANGE && end == s.data() + s.size();
}
bool floating(const std::string &s, double &v)
{
  if (s.empty() || s.find_first_not_of("+-0123456789.eE") != std::string::npos) return false;
  char *end = nullptr; errno = 0; v = strtod(s.c_str(), &end);
  return end == s.data() + s.size() && errno != ERANGE && std::isfinite(v);
}
bool date(const std::string &s, bool datetime)
{
  if (s.size() < 10 || s[4] != '-' || s[7] != '-') return false;
  for (size_t i = 0; i < 10; ++i) if (i != 4 && i != 7 && (s[i] < '0' || s[i] > '9')) return false;
  const int y = atoi(s.substr(0,4).c_str()), m = atoi(s.substr(5,2).c_str()), d = atoi(s.substr(8,2).c_str());
  static const int days[] = {0,31,28,31,30,31,30,31,31,30,31,30,31};
  if (y < 1 || y > 9999 || m < 1 || m > 12 || d < 1
      || d > days[m] + (m == 2 && y%4 == 0 && (y%100 != 0 || y%400 == 0))) return false;
  if (!datetime) return s.size() == 10;
  if (s.size() < 19 || (s[10] != ' ' && s[10] != 'T' && s[10] != 't') || s[13] != ':' || s[16] != ':') return false;
  for (size_t i = 11; i < s.size(); ++i) {
    if (i == 13 || i == 16) continue;
    if (i == 19 && s[i] == '.' && s.size() > 20 && s.size() <= 26) continue;
    if (s[i] < '0' || s[i] > '9') return false;
  }
  return (s.size() == 19 || (s.size() > 20 && s[19] == '.' && s.size() <= 26))
      && atoi(s.substr(11,2).c_str()) < 24 && atoi(s.substr(14,2).c_str()) < 60
      && atoi(s.substr(17,2).c_str()) < 60;
}
Type detect(const Cell &c)
{
  if (c.null) return Type::NIL;
  const std::string s = lower(c.text);
  int64_t n = 0; double f = 0;
  if (s == "true" || s == "false") return Type::BOOLEAN;
  if (integer(s,n)) return Type::BIGINT;
  // Integer overflow must not silently lose precision by becoming DOUBLE.
  if (s.find_first_of(".eE") != std::string::npos && floating(s,f)) return Type::DOUBLE;
  if (date(s,false)) return Type::DATE;
  if (date(s,true)) return Type::DATETIME;
  return Type::VARCHAR;
}
Type widen(Type a, Type b)
{
  if (a == Type::NIL) return b;
  if (b == Type::NIL || a == b) return a;
  if ((a == Type::BIGINT && b == Type::DOUBLE) || (b == Type::BIGINT && a == Type::DOUBLE)) return Type::DOUBLE;
  if ((a == Type::DATE && b == Type::DATETIME) || (b == Type::DATE && a == Type::DATETIME)) return Type::DATETIME;
  return Type::VARCHAR;
}
std::string node_text(const ParseNode *n)
{
  return n != nullptr && n->str_value_ != nullptr ? std::string(n->str_value_, n->str_len_) : std::string();
}
int literal(const ParseNode *n, std::string &s)
{
  if (n == nullptr) return error("File SQL requires literal arguments");
  if (n->type_ == T_VARCHAR || n->type_ == T_CHAR || n->type_ == T_IDENT) {
    s = node_text(n); return OB_SUCCESS;
  }
  if (n->type_ == T_BOOL) { s = n->value_ ? "true" : "false"; return OB_SUCCESS; }
  if (n->type_ == T_INT) { s = std::to_string(n->value_); return OB_SUCCESS; }
  if (n->type_ == T_OP_NEG && n->num_child_ == 1 && n->children_[0]->type_ == T_INT) {
    s = "-" + std::to_string(n->children_[0]->value_); return OB_SUCCESS;
  }
  return error("File SQL requires literal arguments");
}
int options(const ParseNode *list, Config &c, bool copy)
{
  if (list == nullptr) return OB_SUCCESS;
  std::set<std::string> seen;
  for (int i = copy ? 0 : 1; i < list->num_child_; ++i) {
    const ParseNode *n = list->children_[i];
    if (n == nullptr || n->type_ != T_OP_EQ || n->num_child_ != 2) return OB_ERR_PARSE_SQL;
    const ParseNode *key = n->children_[0];
    if (key->type_ == T_COLUMN_REF && key->num_child_ == 3 && key->children_[0] == nullptr
        && key->children_[1] == nullptr) key = key->children_[2];
    const std::string k = lower(node_text(key));
    std::string v;
    int ret = literal(n->children_[1],v);
    if (ret != OB_SUCCESS) return ret;
    if (!seen.insert(k).second) return error("Duplicate File SQL option");
    if (k == "header") {
      if (lower(v) != "true" && lower(v) != "false" && v != "0" && v != "1") return error("Invalid header option");
      c.header = lower(v) == "true" || v == "1";
    } else if (k == "delimiter" || k == "delim" || k == "sep" || k == "quote" || k == "escape") {
      if (v.size() != 1 || v[0] == '\0' || v[0] == '\r' || v[0] == '\n') return error("CSV options require one non-newline byte");
      if (k == "quote") c.quote = v[0]; else if (k == "escape") c.escape = v[0]; else c.delimiter = v[0];
    } else if (k == "nullstr" || k == "null") {
      if (v.size() > 1024) return error("CSV nullstr is too long");
      c.nullstr = v;
    } else if (k == "sample_size") {
      if (v != "-1") return error("File SQL only supports sample_size=-1");
    } else if (k == "format") {
      if (lower(v) != (copy ? "csv" : "newline_delimited")) return error("Unsupported File SQL format");
    } else {
      return error("Unknown File SQL option");
    }
  }
  if (c.delimiter == c.quote || c.delimiter == c.escape) return error("CSV delimiter conflicts with quote/escape");
  return OB_SUCCESS;
}
} // namespace

bool is_config(const ObString &s)
{
  return s.length() >= static_cast<int64_t>(sizeof(MAGIC)-1)
      && MEMCMP(s.ptr(),MAGIC,sizeof(MAGIC)-1) == 0;
}
bool is_table(const ObRawExpr *expr)
{
  return expr != nullptr && expr->is_const_raw_expr() && expr->get_result_type().is_string_type()
      && is_config(static_cast<const ObConstRawExpr *>(expr)->get_value().get_string());
}
int check_enabled(ObSQLSessionInfo &session)
{
  bool enabled = false;
  int ret = session.get_sys_variable(share::SYS_VAR_ENABLE_FILE_SQL, enabled);
  return ret != OB_SUCCESS ? ret : enabled ? OB_SUCCESS : error("File SQL is disabled; SET SESSION enable_file_sql=ON");
}
int secure_path(ObSQLSessionInfo &session, const std::string &path, bool output, std::string &canonical)
{
  if (path.empty() || path.size() >= PATH_MAX || path.find('\0') != std::string::npos
      || path.find("://") != std::string::npos) return error("Invalid local File SQL path");
  char resolved[PATH_MAX];
  std::string input = path;
  if (output) {
    const size_t slash = path.find_last_of('/');
    const std::string parent = slash == std::string::npos ? "." : slash == 0 ? "/" : path.substr(0,slash);
    const std::string name = slash == std::string::npos ? path : path.substr(slash+1);
    if (name.empty() || name == "." || name == "..") return error("Invalid COPY target");
    if (realpath(parent.c_str(),resolved) == nullptr) return error("COPY parent directory is unavailable");
    canonical = std::string(resolved) + (std::string(resolved) == "/" ? "" : "/") + name;
  } else {
    if (realpath(path.c_str(),resolved) == nullptr) return error("File SQL source does not exist");
    canonical = resolved;
  }
  ObString setting;
  int ret = session.get_secure_file_priv(setting);
  if (ret != OB_SUCCESS) return ret;
  const std::string allowed(setting.ptr() == nullptr ? "" : std::string(setting.ptr(),setting.length()));
  if (lower(allowed) == "null") return error("secure_file_priv disables File SQL access");
  if (!allowed.empty()) {
    if (realpath(allowed.c_str(),resolved) == nullptr || !contains(resolved,canonical))
      return error("File SQL path is outside secure_file_priv");
  }
  return OB_SUCCESS;
}
const char *type_name(Type t)
{
  static const char *names[] = {"VARCHAR","BOOLEAN","BIGINT","DOUBLE","DATE","DATETIME","VARCHAR"};
  return names[static_cast<int>(t)];
}
ObObjType obj_type(Type t)
{
  switch (t) {
    case Type::BOOLEAN: return ObTinyIntType;
    case Type::BIGINT: return ObIntType;
    case Type::DOUBLE: return ObDoubleType;
    case Type::DATE: return ObDateType;
    case Type::DATETIME: return ObDateTimeType;
    default: return ObVarcharType;
  }
}
int pack(const Config &c, ObIAllocator &allocator, ObString &text)
{
  rapidjson::StringBuffer buf;
  rapidjson::Writer<rapidjson::StringBuffer> w(buf);
  w.StartObject();
  w.Key("format"); w.String(c.format.data(),c.format.size());
  w.Key("path"); w.String(c.path.data(),c.path.size());
  w.Key("nullstr"); w.String(c.nullstr.data(),c.nullstr.size());
  w.Key("delimiter"); w.Int(c.delimiter); w.Key("quote"); w.Int(c.quote); w.Key("escape"); w.Int(c.escape);
  w.Key("header"); w.Bool(c.header);
  w.Key("device"); w.Uint64(c.device); w.Key("inode"); w.Uint64(c.inode);
  w.Key("size"); w.Int64(c.size); w.Key("mtime"); w.Int64(c.mtime); w.Key("ctime"); w.Int64(c.ctime);
  w.Key("columns"); w.StartArray();
  for (const Column &col : c.columns) {
    w.StartArray(); w.String(col.name.data(),col.name.size()); w.Int(static_cast<int>(col.type)); w.Bool(col.nullable); w.Int(col.scale); w.EndArray();
  }
  w.EndArray(); w.EndObject();
  std::string s = std::string(MAGIC,sizeof(MAGIC)-1) + std::string(buf.GetString(),buf.GetSize());
  return ob_write_string(allocator,ObString(s.size(),s.data()),text);
}
int unpack(const ObString &s, Config &c)
{
  if (!is_config(s) || s.length() > 2 * 1024 * 1024) return error("Invalid File SQL configuration");
  rapidjson::Document d;
  d.Parse(s.ptr()+sizeof(MAGIC)-1,s.length()-(sizeof(MAGIC)-1));
  if (d.HasParseError() || !d.IsObject()) return error("Invalid File SQL configuration");
  for (const char *k : {"format","path","nullstr"}) if (!d.HasMember(k) || !d[k].IsString()) return error("Invalid File SQL configuration");
  for (const char *k : {"delimiter","quote","escape"}) if (!d.HasMember(k) || !d[k].IsInt()) return error("Invalid File SQL configuration");
  for (const char *k : {"device","inode"}) if (!d.HasMember(k) || !d[k].IsUint64()) return error("Invalid File SQL configuration");
  for (const char *k : {"size","mtime","ctime"}) if (!d.HasMember(k) || !d[k].IsInt64()) return error("Invalid File SQL configuration");
  if (!d.HasMember("header") || !d["header"].IsBool() || !d.HasMember("columns")
      || !d["columns"].IsArray() || d["columns"].Size() > MAX_COLUMNS) return error("Invalid File SQL schema");
  c.format.assign(d["format"].GetString(),d["format"].GetStringLength());
  c.path.assign(d["path"].GetString(),d["path"].GetStringLength());
  c.nullstr.assign(d["nullstr"].GetString(),d["nullstr"].GetStringLength());
  c.header=d["header"].GetBool(); c.delimiter=d["delimiter"].GetInt(); c.quote=d["quote"].GetInt(); c.escape=d["escape"].GetInt();
  c.device=d["device"].GetUint64(); c.inode=d["inode"].GetUint64(); c.size=d["size"].GetInt64(); c.mtime=d["mtime"].GetInt64(); c.ctime=d["ctime"].GetInt64();
  c.columns.clear();
  for (auto &v : d["columns"].GetArray()) {
    if (!v.IsArray() || v.Size()!=4 || !v[0].IsString() || !v[1].IsInt() || v[1].GetInt()<0 || v[1].GetInt()>6 || !v[2].IsBool() || !v[3].IsInt() || v[3].GetInt()<0 || v[3].GetInt()>6) return error("Invalid File SQL column");
    Column col; col.name.assign(v[0].GetString(),v[0].GetStringLength()); col.type=static_cast<Type>(v[1].GetInt()); col.nullable=v[2].GetBool(); col.scale=v[3].GetInt(); c.columns.push_back(col);
  }
  return OB_SUCCESS;
}

Reader::~Reader() { close(); }
void Reader::close()
{
  delete parquet_; parquet_=nullptr;
  if (file_ != nullptr) { fclose(file_); file_ = nullptr; }
  glob_files_.clear(); glob_pos_=0;
}
int Reader::check_unchanged()
{
  if (session_!=nullptr && session_->get_cur_exec_ctx()!=nullptr) {
    const int status=session_->get_cur_exec_ctx()->check_status(); if (status!=OB_SUCCESS) return status;
  }
  if (file_ == nullptr) return OB_SUCCESS;
  struct stat opened{}, named{};
  if (fstat(fileno(file_),&opened)!=0 || stat(config_.path.c_str(),&named)!=0
      || !same(opened,config_) || !same(named,config_)) return error("File SQL source changed during query");
  return OB_SUCCESS;
}
int Reader::open(const Config &config, ObSQLSessionInfo &session,
                 const std::vector<int64_t> &projection, bool inference)
{
  close(); session_=&session; config_=config; line_=1; record_line_=1; row_count_=0; inference_=inference;
  int ret=check_enabled(session);
  if (ret!=OB_SUCCESS) return ret;
  std::string path;
  if (config_.format == "glob") {
    const size_t wildcard=config_.path.find_first_of("*?[");
    const size_t slash=config_.path.rfind('/',wildcard);
    const std::string parent=slash==std::string::npos ? "." : slash==0 ? "/" : config_.path.substr(0,slash);
    if ((ret=secure_path(session,parent,false,path))!=OB_SUCCESS) return ret;
    glob_t matches{};
    const int code=::glob(config_.path.c_str(),GLOB_NOSORT,nullptr,&matches);
    if (code!=0 && code!=GLOB_NOMATCH) { globfree(&matches); return error("File SQL glob failed"); }
    if (matches.gl_pathc>100000) { globfree(&matches); return error("File SQL glob matched too many files"); }
    for (size_t i=0;i<matches.gl_pathc;++i) {
      if ((ret=secure_path(session,matches.gl_pathv[i],false,path))!=OB_SUCCESS) break;
      struct stat st{};
      if (stat(path.c_str(),&st)!=0) { ret=error("File SQL glob entry changed"); break; }
      if (S_ISREG(st.st_mode)) glob_files_.push_back(path);
    }
    globfree(&matches); std::sort(glob_files_.begin(),glob_files_.end());
    return ret;
  }
  if ((ret=secure_path(session,config_.path,false,path))!=OB_SUCCESS) return ret;
  config_.path=path;
  const int fd=::open(path.c_str(),O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
  if (fd<0) return error("Cannot open File SQL source");
  std::string actual;
  ret=secure_path(session,"/proc/self/fd/"+std::to_string(fd),false,actual);
  if (ret!=OB_SUCCESS || actual!=path) { ::close(fd); return error("File SQL source path changed while opening"); }
  struct stat st{};
  if (fstat(fd,&st)!=0 || !S_ISREG(st.st_mode)) { ::close(fd); return error("File SQL source must be a regular file"); }
  if (!inference && !same(st,config_)) { ::close(fd); return error("File SQL source changed since schema binding"); }
  identity(st,config_);
  file_=fdopen(fd,"rb");
  if (file_==nullptr) { ::close(fd); return error("Cannot read File SQL source"); }
  if (config_.format=="parquet") {
    parquet_=new ParquetReader();
    return parquet_->open(file_,config_,projection);
  }
  if (config_.format=="csv") {
    unsigned char bom[3]; const size_t count=fread(bom,1,3,file_);
    if (count!=3 || bom[0]!=0xEF || bom[1]!=0xBB || bom[2]!=0xBF) rewind(file_);
  }
  if (config_.format=="csv" && config_.header && !inference) { std::vector<Cell> header; ret=csv(header); }
  return ret;
}
int Reader::csv(std::vector<Cell> &row)
{
  auto malformed=[&](const char *message) { return record_error(config_,record_line_,message); };
  row.clear(); Cell cell; cell.null=false;
  bool inside=false, after=false, began=false;
  size_t bytes=0;
  for (;;) {
    const int ch=fgetc(file_);
    if (ch==EOF) {
      if (ferror(file_)) return malformed("File SQL read failed");
      if (inside) return malformed("Unterminated CSV quoted field");
      if (!began && row.empty() && cell.text.empty()) return OB_ITER_END;
    }
    if (++bytes>MAX_RECORD) return malformed("File SQL record exceeds 16 MiB");
    if (ch=='\n') ++line_;
    if (inside) {
      if (ch==config_.escape && config_.escape!=config_.quote) {
        const int next=fgetc(file_);
        if (next!=config_.escape && next!=config_.quote) return malformed("Invalid CSV escape");
        cell.text.push_back(next); ++bytes;
      } else if (ch==config_.quote) {
        const int next=fgetc(file_);
        if (next==config_.quote && config_.escape==config_.quote) { cell.text.push_back(ch); ++bytes; }
        else { if (next!=EOF) ungetc(next,file_); inside=false; after=true; }
      } else { cell.text.push_back(ch); }
      continue;
    }
    if (ch==EOF || ch==config_.delimiter || ch=='\n' || ch=='\r') {
      if (!utf8(cell.text)) return malformed("CSV field is not valid UTF-8");
      cell.null=!cell.quoted && cell.text==config_.nullstr;
      row.push_back(std::move(cell)); cell=Cell(); cell.null=false; after=false;
      if (row.size()>MAX_COLUMNS) return malformed("File SQL has too many columns");
      if (ch=='\r') { const int next=fgetc(file_); if (next!='\n' && next!=EOF) ungetc(next,file_); ++line_; }
      if (ch!=config_.delimiter) return OB_SUCCESS;
      began=true;
    } else if (after) {
      return malformed("Characters after CSV closing quote");
    } else if (ch==config_.quote) {
      if (!cell.text.empty()) return malformed("Quote inside unquoted CSV field");
      cell.quoted=true; inside=true; began=true;
    } else { cell.text.push_back(ch); began=true; }
  }
}
int Reader::json(std::vector<Cell> &row)
{
  auto malformed=[&](const char *message) { return record_error(config_,record_line_,message); };
  std::string line;
  for (;;) {
    const int c=fgetc(file_);
    if (c==EOF || c=='\n') {
      if (c=='\n') ++line_;
      if (ferror(file_)) return malformed("JSONL read failed");
      if (line.find_first_not_of(" \t\r")==std::string::npos) {
        if (c==EOF) return OB_ITER_END;
        line.clear(); record_line_=line_; continue;
      }
      break;
    }
    line.push_back(c);
    if (line.size()>MAX_RECORD) return malformed("JSONL record exceeds 16 MiB");
  }
  rapidjson::Document d; d.Parse<rapidjson::kParseValidateEncodingFlag>(line.data(),line.size());
  if (d.HasParseError() || !d.IsObject()) return malformed("JSONL requires one flat object per line");
  if (d.MemberCount()>MAX_COLUMNS) return malformed("JSONL has too many columns");
  row.clear();
  std::set<std::string> seen;
  if (!inference_) row.resize(config_.columns.size());
  for (auto it=d.MemberBegin();it!=d.MemberEnd();++it) {
    const std::string key(it->name.GetString(),it->name.GetStringLength());
    if (!seen.insert(lower(key)).second) return malformed("Duplicate JSONL key");
    auto &v=it->value;
    if (v.IsObject() || v.IsArray()) return malformed("Nested JSONL values are unsupported");
    Cell cell; cell.null=v.IsNull();
    if (v.IsString()) { cell.text.assign(v.GetString(),v.GetStringLength()); cell.quoted=true; }
    else if (!v.IsNull()) { rapidjson::StringBuffer b; rapidjson::Writer<rapidjson::StringBuffer> w(b); v.Accept(w); cell.text.assign(b.GetString(),b.GetSize()); }
    if (inference_) {
      Cell name; name.text=key; name.null=false; row.push_back(name); row.push_back(cell);
    } else {
      size_t j=0; while (j<config_.columns.size() && config_.columns[j].name!=key) ++j;
      if (j==config_.columns.size()) return malformed("JSONL schema changed");
      row[j]=std::move(cell);
    }
  }
  return OB_SUCCESS;
}
int Reader::next(std::vector<Cell> &row)
{
  int ret=OB_SUCCESS;
  if (config_.format=="glob") {
    if (glob_pos_==glob_files_.size()) return OB_ITER_END;
    row.resize(1); row[0].null=false; row[0].text=glob_files_[glob_pos_++];
  } else {
    if (row_count_%1024==0 && (ret=check_unchanged())!=OB_SUCCESS) return ret;
    record_line_=line_;
    ret=parquet_!=nullptr ? parquet_->next(row) : config_.format=="csv" ? csv(row) : json(row);
    if (ret==OB_ITER_END) { const int changed=check_unchanged(); if (changed!=OB_SUCCESS) ret=changed; }
    if (ret==OB_SUCCESS && !inference_ && row.size()!=config_.columns.size()) return record_error(config_,record_line_,"CSV column count mismatch");
  }
  ++row_count_;
  if (ret!=OB_SUCCESS && ret!=OB_ITER_END) LOG_WARN("File SQL source record error",K(ret),K_(line),K_(row_count));
  return ret;
}
int infer(Config &c, ObSQLSessionInfo &session)
{
  if (c.format=="glob") { Column col; col.name="file"; col.type=Type::VARCHAR; c.columns={col}; return OB_SUCCESS; }
  if (c.format=="parquet") {
    const int fd=::open(c.path.c_str(),O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
    struct stat before{},after{},named{};
    if (fd<0) return error("Cannot open Parquet source");
    if (fstat(fd,&before)!=0 || !S_ISREG(before.st_mode)) { ::close(fd); return error("Parquet source must be a regular file"); }
    FILE *file=fdopen(fd,"rb");
    if (file==nullptr) { ::close(fd); return error("Cannot read Parquet source"); }
    identity(before,c);
    std::string actual;
    int ret=secure_path(session,"/proc/self/fd/"+std::to_string(fd),false,actual);
    if (ret==OB_SUCCESS && actual!=c.path) ret=error("Parquet path changed while opening");
    if (ret==OB_SUCCESS) ret=parquet_schema(file,c);
    if (ret==OB_SUCCESS && (fstat(fd,&after)!=0 || stat(c.path.c_str(),&named)!=0 || !same(after,c) || !same(named,c))) ret=error("Parquet changed during schema binding");
    fclose(file); return ret;
  }
  Reader reader; std::vector<int64_t> projection; std::vector<Cell> row;
  int ret=reader.open(c,session,projection,true);
  if (ret!=OB_SUCCESS) return ret;
  struct stat st{};
  if (stat(c.path.c_str(),&st)!=0) return error("File SQL source changed");
  identity(st,c);
  int64_t rows=0;
  if (c.format=="csv") {
    ret=reader.next(row);
    if (ret==OB_ITER_END) return error("Cannot infer schema of an empty CSV file");
    if (ret!=OB_SUCCESS) return ret;
    std::set<std::string> used;
    for (size_t i=0;i<row.size();++i) {
      Column col;
      const std::string base=c.header && !row[i].text.empty() ? row[i].text : "column"+std::to_string(i);
      col.name=base; int suffix=2;
      while (!used.insert(lower(col.name)).second) col.name=base+"__"+std::to_string(suffix++);
      if (col.name.size()>256 || col.name.find('\0')!=std::string::npos) return record_error(c,reader.line(),"Invalid CSV column name");
      if (!c.header) { col.type=detect(row[i]); col.nullable=row[i].null; if (col.type==Type::DATETIME && row[i].text.size()>20) col.scale=row[i].text.size()-20; }
      c.columns.push_back(col);
    }
    if (!c.header) ++rows;
  }
  while ((ret=reader.next(row))==OB_SUCCESS) {
    if (c.format=="csv") {
      if (row.size()!=c.columns.size()) return record_error(c,reader.line(),"CSV record has a different column count");
      for (size_t i=0;i<row.size();++i) {
        c.columns[i].type=widen(c.columns[i].type,detect(row[i]));
        c.columns[i].nullable|=row[i].null;
        if (detect(row[i])==Type::DATETIME && row[i].text.size()>20) c.columns[i].scale=std::max(c.columns[i].scale,static_cast<int>(row[i].text.size()-20));
      }
    } else {
      std::vector<bool> present(c.columns.size(),false);
      for (size_t i=0;i<row.size();i+=2) {
        const std::string &name=row[i].text;
        if (name.empty() || name.size()>256 || name.find('\0')!=std::string::npos) return record_error(c,reader.line(),"Invalid JSONL column name");
        size_t j=0; while (j<c.columns.size() && c.columns[j].name!=name) ++j;
        if (j==c.columns.size()) {
          for (const Column &col:c.columns) if (lower(col.name)==lower(name)) return record_error(c,reader.line(),"JSONL column case conflict");
          Column col; col.name=name; col.nullable=rows>0; c.columns.push_back(col); present.push_back(false);
        }
        if (c.columns.size()>MAX_COLUMNS) return error("JSONL has too many columns");
        present[j]=true; const Cell &v=row[i+1];
        c.columns[j].type=widen(c.columns[j].type,v.quoted && !date(v.text,false) && !date(v.text,true) ? (v.null ? Type::NIL : Type::VARCHAR) : detect(v));
        c.columns[j].nullable|=v.null;
        if (detect(v)==Type::DATETIME && v.text.size()>20) c.columns[j].scale=std::max(c.columns[j].scale,static_cast<int>(v.text.size()-20));
      }
      for (size_t j=0;j<present.size();++j) if (!present[j]) c.columns[j].nullable=true;
    }
    ++rows;
  }
  if (ret!=OB_ITER_END) return ret;
  if (c.columns.empty()) return error("Cannot infer an empty JSONL schema");
  for (Column &col:c.columns) if (col.type==Type::NIL) { col.type=Type::VARCHAR; col.nullable=true; }
  return OB_SUCCESS;
}
int bind(const ParseNode &node, ObSQLSessionInfo &session, Config &c)
{
  int ret=check_enabled(session);
  if (ret!=OB_SUCCESS) return ret;
  if (node.num_child_!=3 || node.children_[0]==nullptr || node.children_[1]==nullptr) return OB_ERR_PARSE_SQL;
  const std::string function=lower(node_text(node.children_[0]));
  c.format=function=="read_csv" ? "csv" : (function=="read_json" || function=="read_ndjson") ? "jsonl" : function=="read_parquet" ? "parquet" : function=="glob" ? "glob" : "";
  if (c.format.empty()) return error("Unknown File SQL table function");
  const ParseNode *args=node.children_[1];
  if (args->num_child_<1 || args->children_[0]->type_!=T_VARCHAR) return error("File SQL path must be a string literal");
  if ((ret=literal(args->children_[0],c.path))!=OB_SUCCESS) return ret;
  if ((ret=options(args,c,false))!=OB_SUCCESS) return ret;
  if (c.format!="glob") {
    std::string canonical;
    if ((ret=secure_path(session,c.path,false,canonical))!=OB_SUCCESS) return ret;
    c.path=canonical;
  }
  return infer(c,session);
}
int to_obj(const Cell &cell, Type type, ObObj &value)
{
  if (cell.null) { value.set_null(); return OB_SUCCESS; }
  int64_t n=0; double d=0;
  const ObString text(cell.text.size(),cell.text.data());
  switch (type) {
    case Type::BOOLEAN:
      if (lower(cell.text)!="true" && lower(cell.text)!="false") return error("Invalid BOOLEAN file value");
      value.set_tinyint(lower(cell.text)=="true"); break;
    case Type::BIGINT:
      if (!integer(cell.text,n)) return error("Invalid BIGINT file value");
      value.set_int(n); break;
    case Type::DOUBLE:
      if (!floating(cell.text,d)) return error("Invalid DOUBLE file value");
      value.set_double(d); break;
    case Type::DATE: {
      int32_t days=0;
      if (!date(cell.text,false) || ObTimeConverter::str_to_date(text,days)!=OB_SUCCESS) return error("Invalid DATE file value");
      value.set_date(days); break;
    }
    case Type::DATETIME: {
      ObTimeConvertCtx context(nullptr,false);
      if ((!date(cell.text,true) && !date(cell.text,false)) || ObTimeConverter::str_to_datetime(text,context,n)!=OB_SUCCESS) return error("Invalid DATETIME file value");
      value.set_datetime(n); break;
    }
    default: value.set_varchar(text); value.set_collation_type(CS_TYPE_UTF8MB4_BIN); break;
  }
  return OB_SUCCESS;
}

int make_copy_config(const ParseNode &node, const ObSelectStmt &stmt,
                     ObSQLSessionInfo &session, ObIAllocator &allocator, ObString &text)
{
  int ret=check_enabled(session);
  if (ret!=OB_SUCCESS) return ret;
  if (node.num_child_!=2 || node.children_[0]==nullptr || node.children_[0]->type_!=T_VARCHAR) return OB_ERR_PARSE_SQL;
  Config config; config.format="copy"; config.header=false;
  std::string path;
  if ((ret=literal(node.children_[0],path))!=OB_SUCCESS
      || (ret=options(node.children_[1],config,true))!=OB_SUCCESS
      || (ret=secure_path(session,path,true,config.path))!=OB_SUCCESS) return ret;
  for (int64_t i=0;i<stmt.get_select_item_size();++i) {
    const SelectItem &item=stmt.get_select_item(i);
    const ObString name=item.alias_name_.empty() ? item.expr_name_ : item.alias_name_;
    Column column; column.name.assign(name.ptr(),name.length()); config.columns.push_back(column);
  }
  return pack(config,allocator,text);
}

CopyWriter::~CopyWriter()
{
  if (file_!=nullptr) fclose(file_);
  if (parent_fd_>=0) {
    if (!temporary_.empty()) unlinkat(parent_fd_,temporary_.c_str(),0);
    ::close(parent_fd_);
  }
}
int CopyWriter::open(const ObString &text, ObSQLSessionInfo &session)
{
  session_=&session;
  int ret=check_enabled(session);
  if (ret!=OB_SUCCESS || (ret=unpack(text,config_))!=OB_SUCCESS) return ret;
  std::string path;
  if (config_.format!="copy" || (ret=secure_path(session,config_.path,true,path))!=OB_SUCCESS) return ret==OB_SUCCESS ? OB_INVALID_ARGUMENT : ret;
  const size_t slash=path.find_last_of('/');
  const std::string parent=slash==0 ? "/" : path.substr(0,slash);
  basename_=path.substr(slash+1);
  parent_fd_=::open(parent.c_str(),O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);
  if (parent_fd_<0) return error("Cannot open COPY destination directory");
  std::string actual;
  if ((ret=secure_path(session,"/proc/self/fd/"+std::to_string(parent_fd_),false,actual))!=OB_SUCCESS || actual!=parent)
    return error("COPY destination directory changed while opening");
  struct stat existing{};
  if (fstatat(parent_fd_,basename_.c_str(),&existing,AT_SYMLINK_NOFOLLOW)==0 || errno!=ENOENT)
    return error("COPY target already exists or is inaccessible");
  static std::atomic<uint64_t> sequence{0};
  int fd=-1;
  for (int i=0;i<32 && fd<0;++i) {
    temporary_=".seekdb-copy-"+std::to_string(getpid())+"-"+std::to_string(sequence.fetch_add(1));
    fd=openat(parent_fd_,temporary_.c_str(),O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC|O_NOFOLLOW,0600);
    if (fd<0 && errno!=EEXIST) return error("Cannot create COPY temporary output");
  }
  if (fd<0) return error("Cannot allocate COPY temporary output");
  file_=fdopen(fd,"wb");
  if (file_==nullptr) { ::close(fd); return error("Cannot open COPY output stream"); }
  if (config_.header) {
    std::vector<Cell> names;
    for (const Column &column:config_.columns) { Cell c; c.text=column.name; c.null=false; names.push_back(c); }
    ret=write(names);
  }
  return ret;
}
int CopyWriter::write(const std::vector<Cell> &row)
{
  if (file_==nullptr || published_) return OB_ERR_UNEXPECTED;
  std::string line;
  for (size_t i=0;i<row.size();++i) {
    if (i>0) line.push_back(config_.delimiter);
    const Cell &cell=row[i];
    if (cell.null) line+=config_.nullstr;
    else {
      const bool quoted=cell.text.empty() || cell.text==config_.nullstr
          || cell.text.find_first_of(std::string()+config_.delimiter+config_.quote+"\r\n")!=std::string::npos;
      if (quoted) line.push_back(config_.quote);
      for (char c:cell.text) {
        if (quoted && (c==config_.quote || (config_.escape!=config_.quote && c==config_.escape))) line.push_back(config_.escape);
        line.push_back(c);
      }
      if (quoted) line.push_back(config_.quote);
    }
    if (line.size()>MAX_RECORD) return error("COPY record exceeds 16 MiB");
  }
  line.push_back('\n');
  return fwrite(line.data(),1,line.size(),file_)==line.size() ? OB_SUCCESS : error("COPY write failed");
}
int CopyWriter::finish()
{
  if (file_==nullptr || published_) return OB_ERR_UNEXPECTED;
  if (fflush(file_)!=0 || ferror(file_) || fsync(fileno(file_))!=0) return error("COPY flush failed");
  const int closed=fclose(file_); file_=nullptr;
  if (closed!=0) return error("COPY close failed");
  std::string actual;
  const size_t slash=config_.path.find_last_of('/');
  const std::string parent=slash==0 ? "/" : config_.path.substr(0,slash);
  if (session_==nullptr || secure_path(*session_,"/proc/self/fd/"+std::to_string(parent_fd_),false,actual)!=OB_SUCCESS || actual!=parent)
    return error("COPY destination directory changed during query");
  // linkat is an atomic no-replace publication on the same filesystem.
  if (linkat(parent_fd_,temporary_.c_str(),parent_fd_,basename_.c_str(),0)!=0)
    return error("COPY target already exists or cannot be published");
  published_=true;
  unlinkat(parent_fd_,temporary_.c_str(),0);
  temporary_.clear();
  return OB_SUCCESS;
}
} } } // namespace oceanbase::sql::file_sql
