/ save_hdb.q: write trade and quote to disk as a date-partitioned HDB.
/ Run in the q session holding the data:  \l q/save_hdb.q
/ Afterwards, in a fresh q:  \l hdb
/   select from trade where date=2020.03.02, sym=`SPY
/ The date comes from the ITCH file name (S030220 = 2020.03.02); change it for other files.
dt:2020.03.02
.Q.dpft[`:hdb; dt; `sym; `trade]
.Q.dpft[`:hdb; dt; `sym; `quote]
-1 "Saved to hdb/",string dt;
