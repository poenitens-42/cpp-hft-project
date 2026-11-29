/ analytics.q: run in the q session that received the data from itch_to_kdb:
/   \l q/analytics.q
/ Each result is stored in a variable and shown.

mktOpen:0D09:30:00.000000000
mktClose:0D16:00:00.000000000
oneMin:0D00:01:00.000000000
oneSec:0D00:00:01.000000000

show `trade`quote!(count trade;count quote)

/ ---- 1. Per-symbol trade summary --------------------------------------
/ hiddenPct: share of volume traded against non-displayed orders (P messages)
summary:select trades:count i, volume:sum size, vwap:size wavg price, low:min price, high:max price,
  hiddenPct:100*(sum size*kind="P")%sum size by sym from trade
show summary

/ ---- 2. One-minute bars, regular hours ---------------------------------
bars:select open:first price, high:max price, low:min price, close:last price,
  volume:sum size, vwap:size wavg price, trades:count i
  by sym, minute:oneMin xbar time from trade where time within (mktOpen;mktClose)
show 10#bars

/ ---- 3. Quoted spreads, regular hours ---------------------------------
/ Time-weighted: each quote counts for as long as it stayed in force,
/ so a spread that lasted 10 minutes outweighs one that lasted 1 ms.
qrth:update dur:`long$(next time)-time by sym from select from quote where time within (mktOpen;mktClose)
spreads:select quotes:count i, avgSpread:avg ask-bid, twSpread:dur wavg ask-bid,
  twSpreadBps:dur wavg 1e4*(ask-bid)%0.5*bid+ask, avgBidSize:avg bsize, avgAskSize:avg asize
  by sym from qrth where not null bid, not null ask
show spreads

/ ---- 4. Trade classification vs ground truth ---------------------------
/ For E/C trades, side is the TRUE aggressor (known from the rebuilt book).
/ Textbook rules that infer it without the book:
/   quote rule: above the prevailing mid = buy, below = sell, at the mid = unknown
/   tick test : up from the last different price = buy, down = sell
/   Lee-Ready : quote rule, falling back to the tick test when the quote rule is
/               undecided (trade at the mid, or no two-sided quote before it)
/ Prevailing quote = last quote strictly BEFORE the trade's message, so the
/ as-of join is on seq-1 (the quote change the trade itself caused has the same seq).
lit:select from trade where kind in "EC"
/ `g#sym (a hash index on sym) is what makes aj fast on an in-memory table.
/ Without it aj searches all ~6M quotes for every trade and can take many minutes.
qs:update `g#sym from select sym, seq, bid, ask from quote
pre:aj[`sym`seq; update seq:seq-1 from lit; qs]
pre:update seq:seq+1 from pre
/ 0^ : the first trade of each sym has no previous price, so d is null; treat it as no move
/ (in q a null compares below every number, so null<0 would wrongly say "S")
tick:update tt:fills ?[d>0;"B";?[d<0;"S";" "]] by sym from update d:0^price-prev price by sym from trade
pre:pre lj `seq xkey select seq, tt from tick
/ null m (no two-sided quote yet) must be undecided, not "B" (null compares below every price)
cls:update qr:?[null m;" ";?[price>m;"B";?[price<m;"S";" "]]] from update m:0.5*bid+ask from pre
cls:update lr:?[qr=" ";tt;qr] from cls
accuracy:select trades:count i, quoteRulePct:100*avg qr=side, tickTestPct:100*avg tt=side,
  leeReadyPct:100*avg lr=side, quoteRuleUndecidedPct:100*avg qr=" " by sym from cls
show accuracy

/ ---- 5. Price impact ---------------------------------------------------
/ Mid-price move 1 second after each lit trade, in bps, signed by the true
/ aggressor (positive = price moved in the aggressor's direction).
qt:update `g#sym from select sym, time, midAfter:0.5*bid+ask from quote
after:aj[`sym`time; update time:time+oneSec from select sym, time, seq from lit; qt]
imp:(select sym, seq, side, m from cls) lj `seq xkey select seq, midAfter from after
impact:select trades:count i, impactBps:avg 1e4*(?[side="B";1;-1])*(midAfter-m)%m by sym from imp
show impact
