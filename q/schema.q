/ schema.q: tables filled by itch_to_kdb.
/ Start q with:  q q/schema.q -p 5001
/ Column order and types must match KdbPublisher (src/analytics/kdb_publisher.cpp).

/ One row per execution (E, printable C) or non-displayed trade (P).
/ side: true aggressor for E/C ("B"/"S", from the rebuilt book), " " for P.
trade:([] time:`timespan$(); sym:`symbol$(); price:`float$(); size:`long$(); side:`char$(); kind:`char$(); matchno:`long$(); seq:`long$())

/ One row whenever a rebuilt book's top of book changes. bid/ask are 0n when that side is empty.
/ seq = index of the ITCH message that caused the row; a trade and the quote it caused share a seq.
quote:([] time:`timespan$(); sym:`symbol$(); bid:`float$(); bsize:`long$(); ask:`float$(); asize:`long$(); seq:`long$())

/ Called asynchronously by the publisher: table name + list of column vectors.
upd:{[t;x] t insert x}

/ Called synchronously at the start of every run, so reruns don't double-count.
reset:{delete from `trade; delete from `quote;}
