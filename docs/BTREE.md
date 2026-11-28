# B-tree index ya VukangDB (v0.3.1)

## Tatizo
Kabla ya v0.3.1, `SELECT * FROM t WHERE id = 5` ilipita rows zote za table, na kila `INSERT` ilikagua PRIMARY KEY kwa kupita rows zote. Table ya rows 10,000 ilimaanisha hadi ulinganisho 10,000 kila mara. Sasa mti wenye urefu wa takriban ngazi 6 unahitaji ulinganisho wa makumi machache tu (chini ya 50).

## Muundo
- B-tree ya kawaida (minimum degree `BT_T = 4`: keys 3 hadi 7 kwa node). Kuingiza kunagawanya node kwenye njia ya kushuka, kufuta kunakopa au kuunganisha kwenye njia ya kushuka, kwa hiyo kila operesheni ni pasi moja juu hadi chini.
- Mti **hauhifadhi key**, unahifadhi **namba ya slot** ya row. Kazi ya kulinganisha inasoma key moja kwa moja kutoka kwenye row. Kwa hiyo index haiwezi kuwa na nakala ya zamani ya key.
- Ni index ya **column ya kwanza yenye PRIMARY KEY** tu (INT au TEXT).

## Index ni data inayotokana, si data ya msingi
Index ipo kwenye RAM tu. Haina muundo wa disk, haiingii kwenye WAL, na haihitaji recovery. Table ikipakiwa, au ikihitajika mara ya kwanza, inajengwa upya kutoka kwenye rows. Ikiwa na shaka yoyote (kumbukumbu imeisha, key mbili zinazofanana zimepatikana kwenye data ya disk), inatupwa na injini inarudi kupitia rows kama zamani. Jibu ni lilelile, kasi ndiyo inayopungua.

## Inadumishwaje
| Tukio | Kinachofanyika kwa index |
|---|---|
| `INSERT` | key inaingizwa baada ya row kuandikwa |
| `DELETE` | key inaondolewa **kabla** row haijafutwa |
| `UPDATE` ya PRIMARY KEY | key ya zamani inaondolewa kabla, mpya inaingizwa baada |
| `INSERT` iliyoshindwa katikati (`undo_rows`) | keys zilizoingizwa na statement hiyo zinaondolewa |
| `ROLLBACK` / uandishi wa disk ulioshindwa (`tbl_discard`) | index inatupwa |
| COMMIT ukisonga slots (rows zilizofutwa zinaondolewa) | index inatupwa, inajengwa upya inapohitajika |
| COMMIT bila rows zilizofutwa | slots hazibadiliki, index inabaki |

## Inatumikaje
- `WHERE <pk> = x` (hata pamoja na `AND` conditions nyingine): mti unatoa slot moja, kisha `row_matches` inakagua conditions zote, kwa hiyo matokeo ni yaleyale ya scan kamili.
- Ukaguzi wa PRIMARY KEY wa `INSERT` na `UPDATE`.
- `SELECT` inaonyesha `[index]` mwishoni mwa mstari wa `row(s)` pale index imetumika.

## Mipaka (kwa sasa)
- Maswali ya range (`>`, `<`, `ORDER BY`) bado yanapita rows zote. B-tree inaweza kutoa hilo baadaye (`bt_walk` tayari ipo).
- Column ya pili ya PRIMARY KEY (kama ipo) na columns zisizo PRIMARY KEY hazina index.
- Index inajengwa upya (O(n log n)) mara moja baada ya COMMIT iliyofuta rows, na baada ya table kupakiwa.

## Majaribio
- `make test-btree`: B-tree peke yake kwenye host na AddressSanitizer + UBSan. Operesheni za kubahatisha dhidi ya model, majaribio ya kupakia kwa mpangilio, na kushindwa kwa kumbukumbu kunakoigizwa. Tuliithibitisha kwa kuvunja msimbo kwa makusudi (mutation): makosa yote yaligunduliwa.
- `make test-index`: kernel nzima kwenye QEMU. Kila jibu lazima lilingane na model ya Python, ikiwemo ndani ya transactions (ambako index inadumishwa kidogo kidogo) na baada ya reboot.
