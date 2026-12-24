# UNIQUE, FOREIGN KEY na JOIN (v0.3.2)

Toleo hili linaipa VukangDB sheria za uhusiano kati ya tables na uwezo wa kuziunganisha kwenye jibu moja.

## UNIQUE

```sql
CREATE TABLE users (id INT PRIMARY KEY, email TEXT UNIQUE, phone INT UNIQUE, note TEXT)
```

- Thamani ya column ya `UNIQUE` haiwezi kurudiwa. `INSERT` na `UPDATE` zinakataliwa na hakuna kinachobadilika (yote au hakuna, pamoja na INSERT ya rows nyingi).
- `PRIMARY KEY` bado ni ya kipekee na ndiyo pekee yenye B-tree index. `UNIQUE` ya kawaida inakaguliwa kwa kupitia rows.
- Hakuna NULL, kwa hiyo hakuna swali la "NULL nyingi".
- Alama imehifadhiwa kwenye aina ya column (bit `0x40`).

## FOREIGN KEY (RESTRICT)

```sql
CREATE TABLE student (
  id INT PRIMARY KEY, name TEXT, fid INT,
  FOREIGN KEY (fid) REFERENCES faculty(id))
```

Sheria:

| Kitendo | Matokeo |
|---|---|
| `INSERT` ya child ambaye parent wake hayupo | Inakataliwa |
| `UPDATE` ya column ya FK kwenda thamani isiyo kwa parent | Inakataliwa |
| `DELETE` ya row ya parent inayorejelewa | Inakataliwa kabisa: hakuna row inayofutwa (RESTRICT) |
| `UPDATE` ya thamani ya parent inayorejelewa | Inakataliwa |
| `DROP TABLE` ya table inayorejelewa | Inakataliwa |
| Kubadilisha column isiyorejelewa ya parent | Inaruhusiwa |

Masharti wakati wa `CREATE TABLE`:

- Table ya parent lazima iwepo tayari, na column inayorejelewa iwe `PRIMARY KEY` au `UNIQUE`.
- Aina zilingane (INT na INT, TEXT na TEXT).
- FOREIGN KEY zinaandikwa baada ya columns zote. Upeo ni 4 kwa table.
- Table haiwezi kujirejelea yenyewe (self-reference haijaungwa mkono bado).
- Hakuna `ON DELETE CASCADE` wala `SET NULL`: sheria ni RESTRICT tu.

Sheria zinafanya kazi pia ndani ya `BEGIN ... COMMIT`, hata kwa tables zilizoundwa ndani ya transaction hiyo hiyo.

### Muundo wa disk (unaendana nyuma)

FOREIGN KEY zimehifadhiwa kwenye sehemu ya header ya table (512 bytes) iliyokuwa sifuri (padding): rekodi 4 za byte 52 (column, jina la parent, jina la column ya parent). Header bado ni 512 bytes (`_Static_assert`).

- Table iliyoandikwa na v0.3.1 inasomeka kama "hakuna FOREIGN KEY".
- Kernel ya v0.3.1 ikisoma table yenye FOREIGN KEY tu (bila UNIQUE) inaipakia na inahifadhi header kamili, lakini haitekelezi sheria. Table yenye `UNIQUE` inakataliwa na v0.3.1 kama "corrupted" (kushindwa kwa usalama).

## JOIN

```sql
SELECT student.name, faculty.name
  FROM student INNER JOIN faculty ON student.fid = faculty.id
  WHERE faculty.id > 1 ORDER BY student.name LIMIT 10
```

- `INNER JOIN` (au `JOIN`) ya tables **mbili**, kwa usawa wa column moja kila upande (`ON a.x = b.y`, kwa mpangilio wowote).
- Majina yanaweza kuwa `table.column`. Jina lisilo na table linakubaliwa tu kama halipo kwenye tables zote mbili; vinginevyo kosa ni "column ... is in both tables".
- `*`, orodha ya columns, `COUNT(*)`, `SUM/AVG/MIN/MAX(col)`, `WHERE` (hadi masharti 4, upande wowote), `ORDER BY` (column moja, thabiti) na `LIMIT` vinafanya kazi.
- Ikiwa column ya `ON` upande wa pili ni `PRIMARY KEY`, B-tree inatumika (jibu linaonyesha `[index]`); vinginevyo ni nested loop.
- Matokeo yanahesabiwa baada ya `WHERE`; yakizidi **rows 4096** jibu ni kosa wazi ("JOIN result is too large"), hakuna kuacha kimya.
- Mipaka: tables mbili tu, hakuna self-join wala alias (`AS`), hakuna `LEFT/RIGHT JOIN`.
- Pia `table.column` sasa linakubaliwa kwenye `SELECT` ya table moja (qualifier lazima iwe jina la table hiyo).

## Kumbukumbu: pinning

Cache ya tables ina nafasi 16 na huondoa table safi inapojaa. Kwa kuwa statement moja sasa inaweza kuhitaji tables mbili au zaidi (child + parent, au JOIN), tables zinazotumika zinafungwa (`tbl_pin`) hadi mwisho wa statement (`tbl_unpin_all`), ili kiashiria kisibaki kikielekeza kwenye kumbukumbu iliyoachiliwa.

## Majaribio

`make test-join` (`scripts/join_test.py`, checks 75 ndani ya kernel halisi kwenye QEMU): UNIQUE, kila sheria ya FOREIGN KEY na RESTRICT, transactions na ROLLBACK, reboot, JOIN (kila umbo), kikomo cha 4096, na JOIN 40 za kubahatisha dhidi ya model ya Python.
