#!/bin/tclsh
# HammerDB 5.0 TPROC-C consistency check (`checkschema`) on the TidesDB engine.
# Verifies the schema, indexes and stored procedures, then the four TPC-C
# consistency conditions, which span tables written in one transaction:
#   1. W_YTD = sum(D_YTD) per warehouse
#   2. D_NEXT_O_ID - 1 = max(O_ID) = max(NO_O_ID) per district
#   3. max(NO_O_ID) - min(NO_O_ID) + 1 = count(NEW_ORDER) per district
#   4. sum(O_OL_CNT) = count(ORDER_LINE) per district
# A lost or partially applied transaction breaks at least one of them. Prints
# "Schema has been checked successfully" or "FINISHED FAILED".
# Placeholders @X@ filled by the calling script.
dbset db mysql
dbset bm TPC-C
diset connection mysql_host @DBHOST@
diset connection mysql_port 3306
diset tpcc mysql_count_ware @WARE@
diset tpcc mysql_user @USER@
diset tpcc mysql_pass @PASS@
diset tpcc mysql_dbase tpcc
diset tpcc mysql_storage_engine @ENGINE@
diset tpcc mysql_partition false
vudestroy
checkschema
