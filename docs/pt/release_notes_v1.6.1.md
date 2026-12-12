# Notas de versão — v1.6.1

Esta versão foi contribuída por **[@fdcastel](https://github.com/fdcastel)
(F.D.Castel)**: ele achou os dois bugs de resultado errado abaixo (#137,
#139) e os corrigiu (#138, #140). Nosso agradecimento.

**Atualização recomendada.** Antes desta versão, alguns scans devolviam
linhas erradas ou faltando, sem nenhum erro. Sem funções ou settings
novas; o ATTACH padrão continua somente leitura.

## Corrigido

### Linhas erradas: filtros que ninguém aplicava (#137, #138)

Um filtro `WHERE` que o scan não conseguia mandar ao Firebird não era
aplicado por ninguém, então o scan devolvia linhas que a consulta exclui.
Agora o scan aplica todo filtro que o SQL remoto não aplica. Afetados:

- um filtro na coluna de um `ORDER BY ... LIMIT`, como
  `WHERE ID > 100 ORDER BY ID LIMIT 10`. O filtro também volta a chegar ao
  Firebird, em vez de ler a tabela inteira;
- comparações com colunas `TIMESTAMP WITH TIME ZONE` e `BLOB` binário;
- comparações com uma data ou hora que o Firebird não guarda: infinita,
  antes do ano 1, depois do ano 9999, ou `TIME '24:00:00'` (desde a v1.5.0).

### Linhas faltando: listas `IN` de texto e a collation da coluna (#139, #140)

`IN` numa coluna texto, ou `C = 'a' OR C = 'b'`, perdia as linhas iguais a
um valor só para o Firebird: por uma collation que ignora caixa ou acento
(`UNICODE_CI`, `WIN_PTBR`), ou com espaços no fim. Agora o Firebird decide
sozinho, como já fazia com `=` e `NOT IN`.

- No DuckDB 2.x essas listas agora chegam ao Firebird, em vez de ler a
  tabela inteira.
- Um `OR` que mistura outras condições não é coberto: veja "Filtros
  aplicados pelo proprio scan" no manual de funções.
- Uma lista que o scan não consegue mandar inteira (valores demais, ou um
  valor que ele não consegue mandar no charset da coluna) aparece como
  `TEXT_IN_BYTEWISE` em `not_pushed_reasons`, então
  `firebird_unpushed_mode = 'error'` para a consulta.

### Texto maior que a coluna (#123, #138, #140)

- Uma constante texto maior que a coluna (`C = 'abcdef'` num `VARCHAR(5)`)
  derrubava o scan. Numa lista `IN` / `NOT IN`, os valores que cabem
  continuam indo ao Firebird.
- Um texto maior só por espaços no fim vai ao Firebird sem eles quando a
  collation da coluna é `PAD SPACE`; com uma collation `NO PAD` ele não é
  igual a nenhuma linha, como no Firebird.
- `<`, `<=`, `>`, `>=` comparam um texto maior que a coluna pela collation
  da coluna (até 5000 caracteres; não em colunas `CHARACTER SET NONE` e
  `OCTETS`). O Firebird não usa índice nessas comparações.
- Numa coluna `UNICODE_FSS`, um valor de `IN` com caracteres de 4 bytes
  (emoji) que não cabe podia derrubar o scan.

### Outras correções

- No DuckDB 2.0.1, alguns filtros que combinam `OR`, `AND` e `NOT IN`
  paravam com `INTERNAL Error: Mismatch in input vector sizes`, e depois o
  banco precisava ser reaberto.
- No Firebird 3 e 4, uma lista `IN` ou `NOT IN` com mais de 1500 valores
  derrubava o scan.
- Listas `IN` (no DuckDB 1.5) e `NOT IN` com mais valores do que um
  statement Firebird aceita (32767) derrubavam o scan. Listas `NOT IN` de
  texto desse tamanho ainda derrubam.
- Uma lista `NOT IN` com um valor que a coluna não guarda chegava duas vezes
  ao Firebird.

## Limitação conhecida

As issues abertas do Firebird
[#9227](https://github.com/FirebirdSQL/firebird/issues/9227) e
[#9301](https://github.com/FirebirdSQL/firebird/issues/9301) ainda podem
fazer um scan particionado, e o snapshot de transação, misturar dois
estados confirmados no Firebird 4/5 numa corrida estreita. Isso afeta só
leituras.

## Validação

- Matriz completa de CI Firebird 3/4/5 no DuckDB v1.5.6 e v2.0.1, mais os
  builds Linux e Windows. O `firebird_scan_filters.test` tem um caso para
  cada correção acima.
- Os casos de collation e `NO PAD` foram comparados com o `isql` no
  Firebird 5, em conexões UTF8 e `NONE`.

## Downloads e compatibilidade

Use o pacote compilado para a sua linha do DuckDB:

- `duckdb-firebird-1.6.1-linux-x64.tar.gz` e
  `duckdb-firebird-1.6.1-windows-x64.zip`: DuckDB v1.5.6+.
- `duckdb-firebird-1.6.1-linux-x64-duckdb2.tar.gz` e
  `duckdb-firebird-1.6.1-windows-x64-duckdb2.zip`: DuckDB v2.0.1+.

O catálogo da community continua independente desta release do
repositório.
