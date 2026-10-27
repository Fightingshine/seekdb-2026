/* Copyright (c) 2026 OceanBase. Licensed under the Apache License, Version 2.0. */
#define USING_LOG_PREFIX SQL_ENG
#include "sql/engine/basic/file_sql_parquet.h"
#include "lib/utility/ob_macro_utils.h"
#include "lib/compress/zstd_1_3_8/ob_zstd_wrapper.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <set>
#include <unistd.h>
#include <zlib.h>

namespace oceanbase { namespace sql { namespace file_sql {
using namespace common;
namespace {
int parquet_error(const char *s) { LOG_USER_ERROR(OB_NOT_SUPPORTED,s); return OB_NOT_SUPPORTED; }
uint64_t little(const unsigned char *s, size_t n)
{
  uint64_t v=0; for (size_t i=0;i<n;++i) v|=static_cast<uint64_t>(s[i])<<(i*8); return v;
}
bool varint(const unsigned char *data,size_t size,size_t &pos,uint64_t &v)
{
  v=0;
  for (int shift=0;shift<64;shift+=7) {
    if (pos>=size) return false;
    const unsigned char b=data[pos++];
    if (shift==63 && b>1) return false;
    v|=static_cast<uint64_t>(b&127)<<shift;
    if (!(b&128)) return true;
  }
  return false;
}
struct Thrift {
  int type=0;
  int64_t n=0;
  std::string text;
  std::vector<Thrift> list;
  std::map<int,Thrift> fields;
  bool has(int id) const { return fields.find(id)!=fields.end(); }
  const Thrift &get(int id) const { static const Thrift empty; auto it=fields.find(id); return it==fields.end() ? empty : it->second; }
};
class Compact {
public:
  Compact(const std::string &bytes):data_(reinterpret_cast<const unsigned char *>(bytes.data())),size_(bytes.size()) {}
  bool read(Thrift &v,int type=12,int depth=0)
  {
    if (depth>32 || ++nodes_>131072 || pos_>size_) return false;
    v.type=type; uint64_t n=0;
    switch (type) {
      case 1: v.n=1; return true;
      case 2: v.n=0; return true;
      case 3: if (pos_==size_) return false; v.n=static_cast<int8_t>(data_[pos_++]); return true;
      case 4: case 5: case 6:
        if (!varint(data_,size_,pos_,n)) return false;
        v.n=static_cast<int64_t>((n>>1)^static_cast<uint64_t>(-static_cast<int64_t>(n&1))); return true;
      case 7:
        if (size_-pos_<8) return false;
        pos_+=8; return true;
      case 8:
        if (!varint(data_,size_,pos_,n) || n>size_-pos_ || n>MAX_RECORD) return false;
        v.text.assign(reinterpret_cast<const char *>(data_+pos_),n); pos_+=n; return true;
      case 9: case 10: {
        if (pos_==size_) return false;
        unsigned char head=data_[pos_++]; const int element=head&15; n=head>>4;
        if (n==15 && !varint(data_,size_,pos_,n)) return false;
        if (n>131072 || (n!=0 && (element==0 || element>12))) return false;
        v.list.resize(n);
        for (Thrift &item:v.list) {
          if (element==1 || element==2) {
            if (pos_==size_ || (data_[pos_]!=1 && data_[pos_]!=2)) return false;
            item.type=data_[pos_++]; item.n=item.type==1;
          } else if (!read(item,element,depth+1)) return false;
        }
        return true;
      }
      case 11: {
        if (!varint(data_,size_,pos_,n) || n>65536) return false;
        if (n==0) return true;
        if (pos_==size_) return false;
        const int types=data_[pos_++];
        for (uint64_t i=0;i<n;++i) { Thrift k,val; if (!read(k,types>>4,depth+1) || !read(val,types&15,depth+1)) return false; }
        return true;
      }
      case 12: {
        int previous=0;
        for (;;) {
          if (pos_==size_) return false;
          const unsigned char header=data_[pos_++];
          if (header==0) return true;
          const int field_type=header&15;
          int field=previous+(header>>4);
          if ((header>>4)==0) {
            if (!varint(data_,size_,pos_,n) || n>65535) return false;
            field=static_cast<int>((n>>1)^static_cast<uint64_t>(-static_cast<int64_t>(n&1)));
          }
          if (field<=0 || field_type==0 || field_type>12 || v.has(field)) return false;
          previous=field;
          if (!read(v.fields[field],field_type,depth+1)) return false;
        }
      }
      default: return false;
    }
  }
  size_t position() const { return pos_; }
private:
  const unsigned char *data_;
  size_t size_,pos_=0,nodes_=0;
};
int read_bytes(FILE *file,int64_t offset,size_t length,std::string &data)
{
  if (offset<0 || length>MAX_RECORD) return parquet_error("Parquet page or metadata exceeds 16 MiB");
  data.resize(length); size_t done=0;
  while (done<length) {
    const ssize_t got=pread(fileno(file),&data[done],length-done,offset+done);
    if (got<0 && errno==EINTR) continue;
    if (got<=0) return parquet_error("Truncated Parquet input");
    done+=got;
  }
  return OB_SUCCESS;
}
int metadata(FILE *file,Thrift &meta,int64_t &end)
{
  struct stat st{};
  if (fstat(fileno(file),&st)!=0 || st.st_size<12) return parquet_error("Invalid Parquet file");
  std::string start,tail,footer;
  int ret=read_bytes(file,0,4,start);
  if (ret!=OB_SUCCESS || (ret=read_bytes(file,st.st_size-8,8,tail))!=OB_SUCCESS) return ret;
  if (start!="PAR1" || tail.substr(4)!="PAR1") return parquet_error("Invalid Parquet magic");
  const uint64_t length=little(reinterpret_cast<const unsigned char *>(tail.data()),4);
  if (length>MAX_RECORD || length>static_cast<uint64_t>(st.st_size-12)) return parquet_error("Invalid Parquet footer length");
  end=st.st_size-8-length;
  if ((ret=read_bytes(file,end,length,footer))!=OB_SUCCESS) return ret;
  Compact parser(footer);
  if (!parser.read(meta) || parser.position()!=footer.size() || !meta.has(2) || !meta.has(3) || !meta.has(4)) return parquet_error("Invalid Parquet footer metadata");
  return OB_SUCCESS;
}
struct Physical {
  int type=0, length=0, converted=-1, unit=0;
  bool nullable=false;
};
int schema(const Thrift &meta,Config &config,std::vector<Physical> &physical)
{
  const auto &schema=meta.get(2).list;
  if (schema.empty() || schema.size()>MAX_COLUMNS+1 || schema[0].get(5).n!=static_cast<int64_t>(schema.size()-1)) return parquet_error("Parquet requires a flat schema");
  config.columns.clear(); physical.clear(); std::set<std::string> names;
  for (size_t i=1;i<schema.size();++i) {
    const Thrift &s=schema[i];
    if (!s.has(1) || !s.has(4) || s.get(5).n!=0 || s.get(3).n==2) return parquet_error("Nested or repeated Parquet fields are unsupported");
    Physical p; p.type=s.get(1).n; p.length=s.get(2).n; p.nullable=s.get(3).n==1; p.converted=s.has(6) ? s.get(6).n : -1;
    const Thrift &logical=s.get(10);
    if (logical.has(10)) {
      const int bits=logical.get(10).get(1).n;
      if (bits!=8 && bits!=16 && bits!=32 && bits!=64) return parquet_error("Invalid Parquet integer width");
      const int width=bits==8 ? 0 : bits==16 ? 1 : bits==32 ? 2 : 3;
      p.converted=(logical.get(10).get(2).n ? 15 : 11)+width;
    }
    if (logical.has(6)) p.converted=6;
    if (logical.has(8)) { p.converted=10; p.unit=logical.get(8).get(2).has(1) ? 1 : logical.get(8).get(2).has(2) ? 2 : 3; }
    if (p.converted==9) p.unit=1;
    if (p.converted==10 && p.unit==0) p.unit=2;
    if (p.type<0 || p.type>7 || (p.type==7 && (p.length<=0 || p.length>static_cast<int>(MAX_RECORD)))) return parquet_error("Unsupported Parquet physical type");
    if (p.converted!= -1 && p.converted!=0 && p.converted!=6 && p.converted!=9 && p.converted!=10 && !(p.converted>=11 && p.converted<=18)) return parquet_error("Unsupported Parquet logical type");
    Column col; col.name=s.get(4).text; col.nullable=p.nullable;
    if (col.name.empty() || col.name.size()>256 || !names.insert(col.name).second) return parquet_error("Invalid Parquet column name");
    col.type=p.type==0 ? Type::BOOLEAN : (p.type==1 || p.type==2) ? Type::BIGINT : (p.type==4 || p.type==5) ? Type::DOUBLE : p.type==3 ? Type::DATETIME : Type::VARCHAR;
    if (p.converted==14) col.type=Type::VARCHAR;
    if (p.converted==6) col.type=Type::DATE;
    if (p.converted==9 || p.converted==10) col.type=Type::DATETIME;
    if ((p.converted==6 && p.type!=1) || ((p.converted==9 || p.converted==10) && p.type!=2)) return parquet_error("Invalid Parquet logical type storage");
    if (col.type==Type::DATETIME) col.scale=p.unit==1 ? 3 : 6;
    config.columns.push_back(col); physical.push_back(p);
  }
  return OB_SUCCESS;
}
bool hybrid(const std::string &bytes,size_t &pos,size_t length,unsigned width,size_t count,std::vector<uint32_t> &out)
{
  if (width>32 || length>bytes.size()-pos || count>MAX_RECORD/sizeof(uint32_t)) return false;
  const auto *data=reinterpret_cast<const unsigned char *>(bytes.data());
  const size_t end=pos+length; out.clear(); out.reserve(count);
  while (out.size()<count) {
    uint64_t run=0;
    if (!varint(data,end,pos,run) || run==0) return false;
    if (run&1) {
      const uint64_t number=(run>>1)*8;
      if ((run>>1)>MAX_RECORD || number*width/8>end-pos) return false;
      const size_t chunk=number*width/8;
      for (uint64_t j=0;j<number && out.size()<count;++j) {
        uint32_t value=0;
        for (unsigned bit=0;bit<width;++bit) {
          const uint64_t offset=j*width+bit;
          value|=((data[pos+offset/8]>>(offset%8))&1U)<<bit;
        }
        out.push_back(value);
      }
      pos+=chunk;
    } else {
      const uint64_t number=run>>1; const size_t size=(width+7)/8;
      if (number>MAX_RECORD || size>end-pos) return false;
      const uint32_t value=little(data+pos,size); pos+=size;
      if (width<32 && value>=(1ULL<<width)) return false;
      const size_t take=std::min<uint64_t>(number,count-out.size()); out.insert(out.end(),take,value);
    }
  }
  return true;
}
bool snappy(const std::string &src,std::string &dst,size_t expected)
{
  const auto *data=reinterpret_cast<const unsigned char *>(src.data()); size_t pos=0,out=0; uint64_t size=0;
  if (!varint(data,src.size(),pos,size) || size!=expected) return false;
  dst.resize(expected);
  while (pos<src.size() && out<expected) {
    const unsigned char tag=data[pos++]; const int kind=tag&3; size_t len=0,offset=0;
    if (kind==0) {
      len=tag>>2;
      if (len<60) ++len;
      else { const size_t n=len-59; if (n>4 || n>src.size()-pos) return false; len=little(data+pos,n)+1; pos+=n; }
      if (len>src.size()-pos || len>expected-out) return false;
      MEMCPY(&dst[out],data+pos,len); pos+=len; out+=len;
    } else {
      const size_t n=kind==1 ? 1 : kind==2 ? 2 : 4;
      if (n>src.size()-pos) return false;
      len=kind==1 ? 4+((tag>>2)&7) : 1+(tag>>2);
      offset=little(data+pos,n); if (kind==1) offset|=(tag&224)<<3; pos+=n;
      if (offset==0 || offset>out || len>expected-out) return false;
      for (size_t i=0;i<len;++i) { dst[out]=dst[out-offset]; ++out; }
    }
  }
  return out==expected && pos==src.size();
}
int decompress(const std::string &src,int codec,size_t expected,std::string &dst)
{
  if (expected>MAX_RECORD) return parquet_error("Parquet page exceeds 16 MiB");
  bool ok=false;
  if (codec==0) { dst=src; ok=dst.size()==expected; }
  else if (codec==1) ok=snappy(src,dst,expected);
  else if (codec==2) {
    dst.resize(expected); z_stream stream{};
    stream.next_in=reinterpret_cast<Bytef *>(const_cast<char *>(src.data())); stream.avail_in=src.size();
    stream.next_out=reinterpret_cast<Bytef *>(&dst[0]); stream.avail_out=expected;
    if (inflateInit2(&stream,15+32)==Z_OK) { const int status=inflate(&stream,Z_FINISH); ok=status==Z_STREAM_END && stream.total_out==expected && stream.avail_in==0; inflateEnd(&stream); }
  } else if (codec==6) {
    dst.resize(expected); size_t actual=0;
    zstd_1_3_8::OB_ZSTD_customMem alloc;
    alloc.opaque=nullptr; alloc.customAlloc=[](void *,size_t n)->void * { return malloc(n); }; alloc.customFree=[](void *,void *p) { free(p); };
    ok=zstd_1_3_8::ObZstdWrapper::decompress(alloc,src.data(),src.size(),&dst[0],expected,actual)==OB_SUCCESS && actual==expected;
  } else return parquet_error("Unsupported Parquet compression codec");
  return ok ? OB_SUCCESS : parquet_error("Corrupt compressed Parquet page");
}
bool plain(const std::string &data,size_t &pos,size_t index,const Physical &p,Cell &cell)
{
  const auto *bytes=reinterpret_cast<const unsigned char *>(data.data());
  cell.null=false; char buffer[128]; int64_t n=0; double d=0; size_t size=0;
  if (p.type==0) {
    if (index/8>=data.size()-pos) return false;
    cell.text=(bytes[pos+index/8]>>(index%8))&1 ? "true" : "false"; return true;
  }
  if (p.type==1 || p.type==4) size=4;
  else if (p.type==2 || p.type==5) size=8;
  else if (p.type==3) size=12;
  else if (p.type==7) size=p.length;
  else if (p.type==6) {
    if (data.size()-pos<4) return false;
    size=little(bytes+pos,4); pos+=4;
  }
  if (size>data.size()-pos) return false;
  if (p.type==6 || p.type==7) { cell.text.assign(data.data()+pos,size); pos+=size; return true; }
  if (p.type==1) n=p.converted==13 ? static_cast<int64_t>(little(bytes+pos,4)) : static_cast<int32_t>(little(bytes+pos,4));
  else if (p.type==2) n=static_cast<int64_t>(little(bytes+pos,8));
  else if (p.type==4) { float f=0; const uint32_t u=little(bytes+pos,4); MEMCPY(&f,&u,4); d=f; }
  else if (p.type==5) { const uint64_t u=little(bytes+pos,8); MEMCPY(&d,&u,8); }
  else if (p.type==3) {
    const int64_t days=static_cast<int64_t>(little(bytes+pos+8,4))-2440588;
    const uint64_t nanos=little(bytes+pos,8);
    if (nanos>=86400000000000ULL || days>2932896 || days< -719162) return false;
    n=days*86400000000LL+nanos/1000;
  }
  pos+=size;
  if (p.type==4 || p.type==5) {
    if (!std::isfinite(d)) return false;
    snprintf(buffer,sizeof(buffer),p.type==4 ? "%.9g" : "%.17g",d); cell.text=buffer;
  } else if (p.converted==6 || p.converted==9 || p.converted==10 || p.type==3) {
    ObObj value;
    if (p.converted==6) value.set_date(n);
    else {
      if (p.unit==1) { if (n>INT64_MAX/1000 || n<INT64_MIN/1000) return false; n*=1000; }
      if (p.unit==3) n/=1000;
      value.set_datetime(n);
    }
    int64_t length=0;
    if (value.print_plain_str_literal(buffer,sizeof(buffer),length)!=OB_SUCCESS) return false;
    cell.text.assign(buffer,length);
  } else if (p.type==2 && p.converted==14) cell.text=std::to_string(static_cast<uint64_t>(n));
  else cell.text=std::to_string(n);
  return true;
}
struct Cursor {
  Physical physical;
  int codec=0;
  int64_t offset=0,end=0,expected=0,seen=0;
  std::vector<Cell> dictionary,page;
  size_t index=0,memory=0;
};
int load_page(FILE *file,Cursor &cursor)
{
  while (cursor.offset<cursor.end) {
    std::string header_bytes;
    int ret=read_bytes(file,cursor.offset,std::min<int64_t>(65536,cursor.end-cursor.offset),header_bytes);
    if (ret!=OB_SUCCESS) return ret;
    Thrift h; Compact parser(header_bytes);
    if (!parser.read(h) || !h.has(1) || !h.has(2) || !h.has(3)) return parquet_error("Invalid Parquet page header");
    const int64_t compressed=h.get(3).n,uncompressed=h.get(2).n;
    cursor.offset+=parser.position();
    if (compressed<0 || uncompressed<0 || compressed>static_cast<int64_t>(MAX_RECORD)
        || uncompressed>static_cast<int64_t>(MAX_RECORD) || compressed>cursor.end-cursor.offset) return parquet_error("Invalid Parquet page bounds");
    std::string payload,data;
    if ((ret=read_bytes(file,cursor.offset,compressed,payload))!=OB_SUCCESS) return ret;
    cursor.offset+=compressed;
    if (h.has(4) && static_cast<uint32_t>(h.get(4).n)!=static_cast<uint32_t>(crc32(0,reinterpret_cast<const Bytef *>(payload.data()),payload.size()))) return parquet_error("Parquet page checksum mismatch");
    const int kind=h.get(1).n;
    if (kind==1) continue;
    if (kind!=0 && kind!=2 && kind!=3) return parquet_error("Unsupported Parquet page type");
    const Thrift &body=h.get(kind==2 ? 7 : kind==3 ? 8 : 5);
    const int64_t count=body.get(1).n;
    if (count<0 || count>static_cast<int64_t>(MAX_RECORD/64)) return parquet_error("Parquet page contains too many values");
    if (kind==2) {
      if (body.get(2).n!=0 || !cursor.dictionary.empty()) return parquet_error("Invalid Parquet dictionary");
      if ((ret=decompress(payload,cursor.codec,uncompressed,data))!=OB_SUCCESS) return ret;
      size_t pos=0; cursor.dictionary.resize(count);
      for (int64_t i=0;i<count;++i) if (!plain(data,pos,i,cursor.physical,cursor.dictionary[i])) return parquet_error("Invalid Parquet dictionary value");
      continue;
    }
    if (cursor.seen+count>cursor.expected) return parquet_error("Parquet value count exceeds row group");
    const int encoding=body.get(kind==3 ? 4 : 2).n;
    std::vector<uint32_t> definitions;
    size_t pos=0;
    if (kind==3) {
      const int64_t levels=body.get(5).n,rep=body.get(6).n;
      if (rep!=0 || levels<0 || levels>compressed || levels>uncompressed) return parquet_error("Invalid Parquet V2 levels");
      if (!cursor.physical.nullable && levels!=0) return parquet_error("Unexpected Parquet definition levels");
      if (cursor.physical.nullable && !hybrid(payload,pos,levels,1,count,definitions)) return parquet_error("Invalid Parquet definition levels");
      std::string values=payload.substr(levels),decoded;
      ret=decompress(values,body.has(7) && body.get(7).n==0 ? 0 : cursor.codec,uncompressed-levels,decoded);
      if (ret!=OB_SUCCESS) return ret;
      data=std::move(decoded); pos=0;
    } else {
      if ((ret=decompress(payload,cursor.codec,uncompressed,data))!=OB_SUCCESS) return ret;
      if (cursor.physical.nullable) {
        if (data.size()<4 || body.get(3).n!=3) return parquet_error("Unsupported Parquet definition encoding");
        const size_t length=little(reinterpret_cast<const unsigned char *>(data.data()),4); pos=4;
        const size_t finish=pos+length;
        if (!hybrid(data,pos,length,1,count,definitions)) return parquet_error("Invalid Parquet definition levels");
        pos=finish;
      }
    }
    size_t valid=count;
    if (cursor.physical.nullable) { valid=0; for (uint32_t def:definitions) { if (def>1) return parquet_error("Invalid Parquet definition level"); valid+=def; } }
    std::vector<uint32_t> indices;
    if ((encoding==2 || encoding==8) && valid>0) {
      if (pos>=data.size() || cursor.dictionary.empty()) return parquet_error("Missing Parquet dictionary");
      const unsigned width=static_cast<unsigned char>(data[pos++]);
      if (!hybrid(data,pos,data.size()-pos,width,valid,indices)) return parquet_error("Invalid Parquet dictionary indices");
    } else if (encoding==3 && cursor.physical.type==0) {
      if (data.size()-pos<4) return parquet_error("Invalid Parquet RLE BOOLEAN");
      const size_t length=little(reinterpret_cast<const unsigned char *>(data.data()+pos),4); pos+=4;
      if (!hybrid(data,pos,length,1,valid,indices)) return parquet_error("Invalid Parquet RLE BOOLEAN");
    } else if (encoding!=0 && encoding!=2 && encoding!=8) return parquet_error("Unsupported Parquet value encoding");
    cursor.page.clear(); cursor.page.resize(count); cursor.index=0;
    size_t value_index=0;
    for (int64_t i=0;i<count;++i) {
      if (cursor.physical.nullable && definitions[i]==0) continue;
      Cell &cell=cursor.page[i];
      if (encoding==2 || encoding==8) {
        if (indices[value_index]>=cursor.dictionary.size()) return parquet_error("Parquet dictionary index out of range");
        cell=cursor.dictionary[indices[value_index]];
      } else if (encoding==3) { cell.null=false; cell.text=indices[value_index] ? "true" : "false"; }
      else if (!plain(data,pos,value_index,cursor.physical,cell)) return parquet_error("Invalid Parquet plain value");
      ++value_index;
    }
    cursor.seen+=count;
    if (count>0) return OB_SUCCESS;
  }
  return OB_ITER_END;
}
} // namespace

struct ParquetReader::Impl {
  FILE *file=nullptr;
  Thrift meta;
  std::vector<Physical> physical;
  std::vector<int64_t> projection;
  std::vector<Cursor> cursors;
  size_t group=0;
  int64_t row=0,group_rows=0,end=0,total_rows=0;
  size_t columns=0;
  int start_group()
  {
    cursors.clear(); row=0;
    if (group>=meta.get(4).list.size()) return OB_ITER_END;
    const Thrift &g=meta.get(4).list[group]; group_rows=g.get(3).n;
    if (group_rows<0 || g.get(1).list.size()!=physical.size()) return parquet_error("Invalid Parquet row group");
    for (int64_t col:projection) {
      const Thrift &chunk=g.get(1).list[col];
      const Thrift &m=chunk.get(3);
      if (!chunk.get(1).text.empty() || !chunk.has(3) || m.get(3).list.size()!=1
          || m.get(5).n!=group_rows || m.get(1).n!=physical[col].type) return parquet_error("Invalid or external Parquet column chunk");
      Cursor c; c.physical=physical[col]; c.codec=m.get(4).n; c.expected=group_rows;
      c.offset=m.has(11) ? std::min(m.get(9).n,m.get(11).n) : m.get(9).n;
      const int64_t length=m.get(7).n;
      if (c.offset<4 || c.offset>end || length<0 || length>end-c.offset) return parquet_error("Invalid Parquet column bounds");
      c.end=c.offset+length; cursors.push_back(std::move(c));
    }
    return OB_SUCCESS;
  }
};
ParquetReader::ParquetReader():impl_(new Impl()) {}
ParquetReader::~ParquetReader() { delete impl_; }
int parquet_schema(FILE *file,Config &config)
{
  Thrift footer; int64_t end=0; std::vector<Physical> types;
  int ret=metadata(file,footer,end);
  return ret==OB_SUCCESS ? schema(footer,config,types) : ret;
}
int ParquetReader::open(FILE *file,const Config &config,const std::vector<int64_t> &projection)
{
  Impl &s=*impl_; s.file=file; s.group=0; s.total_rows=0;
  int ret=metadata(file,s.meta,s.end); if (ret!=OB_SUCCESS) return ret;
  Config actual;
  if ((ret=schema(s.meta,actual,s.physical))!=OB_SUCCESS) return ret;
  if (actual.columns.size()!=config.columns.size()) return parquet_error("Parquet schema changed");
  for (size_t i=0;i<actual.columns.size();++i) {
    if (actual.columns[i].name!=config.columns[i].name || actual.columns[i].type!=config.columns[i].type
        || actual.columns[i].nullable!=config.columns[i].nullable || actual.columns[i].scale!=config.columns[i].scale) return parquet_error("Parquet schema changed");
  }
  s.projection=projection; s.columns=config.columns.size();
  for (int64_t col:projection) if (col<0 || col>=static_cast<int64_t>(s.columns)) return OB_ERR_UNEXPECTED;
  ret=s.start_group(); return ret==OB_ITER_END ? OB_SUCCESS : ret;
}
int ParquetReader::next(std::vector<Cell> &row)
{
  Impl &s=*impl_;
  while (s.group<s.meta.get(4).list.size() && s.row==s.group_rows) {
    ++s.group; const int ret=s.start_group(); if (ret!=OB_SUCCESS && ret!=OB_ITER_END) return ret;
  }
  if (s.group>=s.meta.get(4).list.size()) return s.total_rows==s.meta.get(3).n ? OB_ITER_END : parquet_error("Parquet row count mismatch");
  row.clear(); row.resize(s.columns);
  size_t memory=0;
  for (size_t i=0;i<s.cursors.size();++i) {
    Cursor &c=s.cursors[i];
    if (c.index>=c.page.size()) {
      const int ret=load_page(s.file,c);
      if (ret!=OB_SUCCESS) return ret==OB_ITER_END ? parquet_error("Parquet column ended before row group") : ret;
    }
    if (c.index==0) {
      c.memory=(c.page.size()+c.dictionary.size())*sizeof(Cell);
      for (const Cell &v:c.page) c.memory+=v.text.size();
      for (const Cell &v:c.dictionary) c.memory+=v.text.size();
    }
    memory+=c.memory;
    if (memory>64*1024*1024) return parquet_error("Projected Parquet pages exceed 64 MiB");
    row[s.projection[i]]=c.page[c.index++];
  }
  ++s.row; ++s.total_rows;
  return OB_SUCCESS;
}
} } } // namespace oceanbase::sql::file_sql
