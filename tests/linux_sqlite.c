#include <sqlite3.h>
#include <stdio.h>
#include <unistd.h>
#include <string.h>
static int run(sqlite3 *db, const char *sql) {
 char *err=0; int r=sqlite3_exec(db,sql,0,0,&err);
 if(r) { printf("HBOS_SQLITE: FAIL sql=%s error=%s\n",sql,err?err:"unknown"); sqlite3_free(err); }
 return r;
}
int main(void) {
 const char *path="/var/cache/hbos/sqltest.db"; unlink(path);
 sqlite3 *db=0; int r=sqlite3_open(path,&db);
 if(r) {printf("HBOS_SQLITE: OPEN FAIL %d %s\n",r,sqlite3_errmsg(db));return 1;}
 if(run(db,"PRAGMA mmap_size=16777216; CREATE TABLE t(id INTEGER PRIMARY KEY, s TEXT);"))return 2;
 for(int i=0;i<64;i++) {
  if(run(db,"BEGIN; INSERT INTO t(s) VALUES('hello'); COMMIT;")) return 3;
  sqlite3_stmt *s=0;r=sqlite3_prepare_v2(db,"SELECT MAX(id),COUNT(*) FROM t",-1,&s,0);
  if(r || sqlite3_step(s)!=SQLITE_ROW || sqlite3_column_int(s,0)!=i+1 || sqlite3_column_int(s,1)!=i+1) {
   printf("HBOS_SQLITE: SELECT FAIL i=%d error=%s\n",i,sqlite3_errmsg(db));return 4;
  }
  sqlite3_finalize(s);
 }
 sqlite3_close(db);
 r=sqlite3_open(path,&db);if(r)return 5;
 sqlite3_stmt *s=0;r=sqlite3_prepare_v2(db,"PRAGMA integrity_check",-1,&s,0);
 if(r || sqlite3_step(s)!=SQLITE_ROW || strcmp((const char*)sqlite3_column_text(s,0),"ok")) {
  printf("HBOS_SQLITE: INTEGRITY FAIL %s\n",sqlite3_errmsg(db));return 6;
 }
 sqlite3_finalize(s);sqlite3_close(db);
 puts("HBOS_SQLITE: PASS (64 transactions, mmap, reopen, integrity_check)");return 0;
}
