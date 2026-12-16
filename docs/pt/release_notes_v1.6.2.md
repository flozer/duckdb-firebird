# Notas de versão — v1.6.2

**Atualização recomendada** se você filtra colunas texto declaradas
`CHARACTER SET NONE`, comuns em bancos legados. Antes desta versão, alguns
scans devolviam linhas erradas ou faltando, sem nenhum erro. Sem funções ou
settings novas; o ATTACH padrão continua somente leitura.

## Corrigido

### Linhas faltando em colunas texto `CHARACTER SET NONE` (#143)

Um filtro numa coluna NONE `CHAR` / `VARCHAR` ficava no DuckDB, que compara
texto byte a byte. O Firebird compara texto NONE pela ordem dos bytes com
`PAD SPACE`, então espaços no fim não contam. Resultado:

- uma linha gravada como `'ABC '` faltava em `C = 'ABC'`,
  `C IN ('ABC', ...)` e `C = 'ABC' OR C = 'X'`, e sobrava em
  `C NOT IN ('ABC')`;
- `C = 'ABC   '` não devolvia nenhuma linha.

Um filtro cujas constantes de texto são todas ASCII agora vai ao Firebird,
sem `none_pushdown`: `=`, `<>`, `<`, `<=`, `>`, `>=`, `BETWEEN`, `IN`,
`NOT IN` e um `OR` desses. Os bytes ASCII são os mesmos em todo
`none_encoding`. Um filtro com constante não-ASCII continua no scan e é
reportado como `NONE_CHARSET`; `none_pushdown=true` continua mandando `=` e
`IN` nesses casos.

Num banco real de ERP de 76 GB, 600 filtros amostrados passaram de 526 para
588 iguais à resposta do próprio Firebird. Os 12 que sobram são artefato do
teste, não do scan: ele mandava literais UTF-8 contra dados de um byte.

### `OR` de comparações numa coluna texto (#143)

`C = 'ABC' OR C > 'X'` era conferido de novo pelo DuckDB byte a byte, que
descartava linhas iguais só pelo `PAD SPACE` ou pela collation da coluna.
Acontecia em todo charset, UTF8 inclusive. Agora o scan manda o `OR` inteiro
ao Firebird quando toda parte pode ir. Uma parte `NULL` constante do `OR` é
ignorada.

### `LIKE 'ABC %'` em colunas `PAD SPACE` (#143)

O DuckDB transforma `LIKE 'ABC %'` numa faixa com limite inferior `'ABC '`,
e o Firebird considera `'ABC' >= 'ABC '` verdadeiro, então a linha `'ABC'`
voltava. Acontecia em todo charset. Um limite de faixa que termina em espaço,
ou tem um byte abaixo do espaço, agora é comparado pelo scan, byte a byte; o
outro limite continua indo ao Firebird.

**Comportamento alterado:** um limite de faixa explícito com espaços no fim,
como `C >= 'joao   '`, agora é comparado byte a byte, e não pelo Firebird. O
scan não tem como diferenciá-lo de um `LIKE` reescrito.

*Restrito depois da v1.6.2 (#145):* só um limite da faixa que o DuckDB faz de
um `LIKE` de prefixo (`C >= 'joao '` com seu par `C < 'joao!'`) é comparado
byte a byte, quando termina em espaço ou tem um byte abaixo do espaço; qualquer
outro limite vai ao Firebird. Veja o `CHANGELOG`.

### Filtros reportados

`firebird_unpushed_mode = 'error'` agora para estes filtros, que o DuckDB
comparava byte a byte sem motivo em `not_pushed_reasons`:

- um `OR` que não pode ir inteiro ao Firebird, também quando outro filtro da
  coluna foi enviado;
- uma lista `IN` não-ASCII numa coluna NONE ao lado de um filtro enviado, ou
  com um `NULL` nela, também no DuckDB 2.0.

### Outras correções

- Uma faixa com texto maior que uma coluna NONE vai ao Firebird, como nos
  outros charsets.
- Um `NOT IN` de valores que a coluna não comporta manda `IS NOT NULL`.
- Com `none_pushdown=true`, uma lista `IN` longa que o scan envia não é mais
  reportada também como `TEXT_IN_BYTEWISE`.

## Limites conhecidos

Nestes casos o DuckDB continua comparando texto byte a byte, sem
`PAD SPACE` nem collation, como na v1.6.1:

- um `OR` entre colunas diferentes (`C = 'ABC' OR ID = 4`);
- um filtro conferido de novo acima de uma CTE `MATERIALIZED`;
- um prefixo de `LIKE` quando os valores gravados têm caracteres de controle.

As issues abertas do Firebird
[#9227](https://github.com/FirebirdSQL/firebird/issues/9227) e
[#9301](https://github.com/FirebirdSQL/firebird/issues/9301) ainda podem
fazer um scan particionado, e o snapshot de transação, misturar dois estados
confirmados no Firebird 4/5 numa corrida estreita. Isso afeta só leituras.

## Validação

- Matriz completa de CI Firebird 3/4/5 no DuckDB v1.5.6 e v2.0.1, mais os
  builds Linux e Windows. O `firebird_scan_filters.test` tem casos NONE e
  UTF8 para cada correção acima; eles falham na v1.6.1.
- As formas de filtro foram comparadas com o `isql` no Firebird 5, em
  conexões UTF8 e `NONE`, com e sem `none_pushdown`.

## Downloads e compatibilidade

Use o pacote compilado para a sua linha do DuckDB:

- `duckdb-firebird-1.6.2-linux-x64.tar.gz` e
  `duckdb-firebird-1.6.2-windows-x64.zip`: DuckDB v1.5.6+.
- `duckdb-firebird-1.6.2-linux-x64-duckdb2.tar.gz` e
  `duckdb-firebird-1.6.2-windows-x64-duckdb2.zip`: DuckDB v2.0.1+.

O catálogo da community continua independente desta release do
repositório.
