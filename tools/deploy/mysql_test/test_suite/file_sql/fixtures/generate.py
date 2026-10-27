#!/usr/bin/env python3
"""Regenerate independent fixtures with Apache PyArrow 20.0.0 (test only)."""
from pathlib import Path
import pyarrow as pa
import pyarrow.parquet as pq
import datetime as dt
import base64,json,tempfile
out=Path(__file__).resolve().parent
rows={
 'id': pa.array([1,2,3,4,5,6,7],type=pa.int64()),
 'small': pa.array([-2147483648,None,0,2,3,4,2147483647],type=pa.int32()),
 'score': pa.array([1.25,None,-2.5,0.,3.75,4.5,8.],type=pa.float64()),
 'active': pa.array([True,None,False,True,False,True,True],type=pa.bool_()),
 'name': pa.array(['a','b',None,'hello,\nworld','say "hi"','你好',''],type=pa.string()),
 'day': pa.array([dt.date(2024,2,29),None,dt.date(1970,1,1),dt.date(1969,12,31),dt.date(2026,8,1),None,dt.date(2030,1,1)],type=pa.date32()),
 'created': pa.array([dt.datetime(2026,8,1,10,11,12,123456),None,dt.datetime(1970,1,1),dt.datetime(1969,12,31,23,59,59),dt.datetime(2024,2,29,1),None,dt.datetime(2030,1,1)],type=pa.timestamp('us')),
}
table=pa.table(rows)
meta={}
with tempfile.TemporaryDirectory() as tmp:
 for name,codec,version,dictionary in [('plain','NONE','1.0',False),('snappy','snappy','1.0',True),('gzip','gzip','1.0',True),('zstd','zstd','1.0',True),('v2','snappy','2.0',True)]:
  path=Path(tmp)/(name+'.parquet')
  pq.write_table(table,path,compression=codec,data_page_version=version,use_dictionary=dictionary,row_group_size=3,write_page_checksum=True)
  assert pq.read_table(path).equals(table)
  if name=='plain':
   column=pq.ParquetFile(path).metadata.row_group(0).column(0)
   damaged=bytearray(path.read_bytes())
   damaged[column.data_page_offset+column.total_compressed_size-1]^=1
   (out/'corrupt_id.parquet.b64').write_text(base64.b64encode(damaged).decode()+'\n')
  (out/(name+'.parquet.b64')).write_text(base64.b64encode(path.read_bytes()).decode()+'\n')
  meta[name]={'codec':codec,'data_page_version':version,'dictionary':dictionary,'rows':7,'row_groups':pq.ParquetFile(path).num_row_groups,'bytes':path.stat().st_size}
 unsigned=pa.table({'u32':pa.array([0,4294967295,None],type=pa.uint32()),'u64':pa.array([0,18446744073709551615,None],type=pa.uint64())})
 unsigned_path=Path(tmp)/'unsigned.parquet'
 pq.write_table(unsigned,unsigned_path,compression='NONE',row_group_size=2,write_page_checksum=True)
 assert pq.read_table(unsigned_path).equals(unsigned)
 (out/'unsigned.parquet.b64').write_text(base64.b64encode(unsigned_path.read_bytes()).decode()+'\n')
(out/'parquet_manifest.json').write_text(json.dumps({'writer':'Apache PyArrow '+pa.__version__,'fixtures':meta},indent=2)+'\n')
print(meta)
