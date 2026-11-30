# Notas de versão — v1.5.0

Esta versão foi contribuída por **[@fdcastel](https://github.com/fdcastel)
(F.D.Castel)**. O caminho de escrita que ele propôs na
[#120](https://github.com/flozer/duckdb-firebird/issues/120), o
`firebird_query`
([#115](https://github.com/flozer/duckdb-firebird/issues/115)), o
cancelamento de consultas e as correções abaixo são trabalho dele. Nosso
agradecimento: esta versão existe graças a essa contribuição.

O destaque é um **caminho de escrita opt-in**. A extensão continua lendo
por padrão: nada é gravado sem que o ATTACH seja aberto com a opção
`READ_WRITE` do DuckDB, e as leituras mantêm suas próprias conexões e
transações somente leitura. As consultas existentes não mudam.

## Adicionado

### Escrita opt-in: `READ_WRITE`, `firebird_execute`, `INSERT INTO` (#121, #122, #124)

```sql
ATTACH 'database=C:/data/erp.fdb;user=APP_WRITER;password=secret'
  AS fb (TYPE firebird, READ_WRITE);

SELECT * FROM firebird_execute('fb', 'UPDATE CUSTOMER SET ACTIVE = TRUE WHERE ID = 1');
SELECT * FROM firebird_execute('fb',
    'UPDATE OR INSERT INTO CUSTOMER (ID, NAME) VALUES (?, ?) MATCHING (ID)',
    source := 'SELECT id, name FROM staging_customers');
INSERT INTO fb.main.CUSTOMER SELECT id, name, city FROM staging_customers;
```

- **`firebird_execute(alias, sql)`** executa um comando Firebird (DML,
  DDL, `EXECUTE PROCEDURE`, `EXECUTE BLOCK`) na transação de escrita
  Firebird da transação DuckDB, num segundo pool de conexões do ATTACH
  (`pool = 'write'` em `firebird_pool_stats()`). Em autocommit cada
  chamada é uma transação Firebird; entre `BEGIN` e `COMMIT`, toda escrita
  da transação DuckDB é confirmada ou desfeita junto com ela. No DuckDB
  2.0, em autocommit, a chamada precisa ser o comando inteiro, para que o
  resto do comando não falhe depois de a escrita ter sido confirmada.
- **`source := '<consulta duckdb>'`** executa o comando uma vez por linha
  de uma consulta DuckDB, com os valores da linha como parâmetros. Cada
  valor viaja num tipo Firebird que o representa exatamente, então
  arredondamento, overflow e truncamento são os mesmos do literal
  equivalente, nunca truncamento silencioso. `commit_every := N` confirma a
  cada N linhas; `count_rows := false` pula a contagem de registros.
- **`INSERT INTO fb.main.T`** (e `COPY fb.main.T FROM ...`) insere por um
  `INSERT INTO "T" (...) VALUES (?, ...)` preparado, o único SQL que a
  extensão escreve. A primeira linha que falha desfaz todas as linhas.
  `RETURNING`, `DEFAULT VALUES`, `ON CONFLICT`, `INSERT OR REPLACE` e
  `MERGE` são recusados antes de gravar qualquer linha; `UPDATE`, `DELETE`
  e DDL por `fb.main` não são suportados (use `firebird_execute`).
- **`firebird_clear_cache(alias)`** esquece as tabelas carregadas de um
  ATTACH, para DDL feito fora dele. DDL por `firebird_execute` atualiza o
  `fb.main` sozinho.
- **Proteções.** Comandos de sessão (`SET ROLE`, `ALTER SESSION`, ...) são
  recusados. No Firebird 4+, uma conexão que executou uma transação de
  escrita ou um `firebird_query` recebe `ALTER SESSION RESET` antes de
  voltar ao pool (`SET firebird_pool_session_reset`, padrão `true`). Os
  literais de texto de um comando que menciona `PASSWORD` aparecem
  mascarados no log de consultas e nos erros. Uma escrita espera no máximo
  `SET firebird_write_lock_timeout` segundos (padrão 10) por um lock de
  registro mantido por outra transação.
- **Telemetria.** `firebird_last_query()` e `firebird_query_log()` ganham
  `operation` (`scan`, `query`, `execute`, `insert`), `write_mode`,
  `rows_written` e `rows_affected` (25 colunas).

### Escrita em lote no Firebird 4+ (#125)

`SET firebird_write_batch_size = N`, ou `batch_size := N` numa chamada de
`firebird_execute`, envia as linhas N de cada vez pela interface `IBatch`
do Firebird, em vez de uma ida e volta por linha (padrão 0: uma linha por
vez). Pela rede, inserções grandes passam de minutos para segundos.
`INSERT`, `UPDATE` e `DELETE` vão em lote no Firebird 4+, `EXECUTE
PROCEDURE` e `EXECUTE BLOCK` no Firebird 5+. Firebird 3, bibliotecas
cliente anteriores ao Firebird 4, parâmetros BLOB e comandos que retornam
valores rodam linha a linha, e `not_pushed_reasons` diz o motivo. Os
headers da API OO do Firebird 5.0.3 necessários estão vendorados em
`third_party/firebird-oo/` (IDPL).

### `firebird_query(alias, sql)` (#116)

Executa um `SELECT` Firebird num ATTACH exatamente como escrito
(procedures selecionáveis, CTEs, `FIRST`/`SKIP`, funções Firebird) e
retorna suas linhas, com os tipos que um scan daria. Comandos que não são
`SELECT` falham no bind, e ele roda numa transação somente leitura.
Aparece em `firebird_explain_pushdown()` como
`scan_strategy = 'passthrough'`.

### Interromper uma consulta cancela a requisição Firebird (#119, #126)

Ctrl+C no CLI, ou `interrupt()` num cliente, agora cancela a requisição
Firebird que a consulta espera (`fb_cancel_operation`): uma abertura de
cursor, um fetch ou uma escrita longa termina em fração de segundo, em vez
de esperar o servidor. Uma escrita interrompida é desfeita (as linhas que
um `commit_every` anterior confirmou ficam; dentro de `BEGIN`, a transação
fica aberta até o `ROLLBACK`). A conexão sai do pool, e
`firebird_last_query().error_message` diz se a requisição foi cancelada ou
se a conexão foi fechada.

## Alterado

- Os assets da release e o CI compilam contra o DuckDB v2.0.1 em vez do
  v2.0.0 (#117): o DuckDB só carrega uma extensão C++ na versão exata para
  a qual ela foi compilada, e o v2.0.1 corrige bugs do v2.0.0.

## Corrigido

- Connection strings separadas por espaço
  (`'database=... user=... password=...'`) são lidas como a forma com `;`,
  e os erros de attach não mostram mais a senha (#114).
- O build do community-extensions: um teste precisava de uma biblioteca
  cliente que a imagem da community não tem, e o build MinGW não compilava
  a preparação do comando do `firebird_query` (#125).
- O CI salva o cache do ccache (#112).

## Limitação conhecida

As issues abertas do Firebird
[#9227](https://github.com/FirebirdSQL/firebird/issues/9227) e
[#9301](https://github.com/FirebirdSQL/firebird/issues/9301) ainda podem
fazer um scan particionado, e o snapshot de transação, misturar dois
estados confirmados no Firebird 4/5 numa corrida estreita. Isso afeta só
leituras.

## Validação

- Matriz completa de CI Firebird 3/4/5 no DuckDB v1.5.6 e v2.0.1, mais os
  builds Linux e Windows. O caminho de escrita tem suítes próprias
  (atomicidade, autocommit no DuckDB 2.0, valores exatos de parâmetros,
  `INSERT INTO`, lotes, tipos Firebird 4+, WIN1252), e
  `scripts/check_cancel_writes.py` interrompe escritas em todos os legs,
  conferindo que nada fica gravado.
- O build do community-extensions passou em todas as plataformas (Linux
  amd64/arm64, macOS arm64, Windows MSVC e MinGW) para o DuckDB v2.0.1 e
  v1.5.6.

## Downloads e compatibilidade

Use o pacote compilado para a sua linha do DuckDB:

- `duckdb-firebird-1.5.0-linux-x64.tar.gz` e
  `duckdb-firebird-1.5.0-windows-x64.zip`: DuckDB v1.5.6+.
- `duckdb-firebird-1.5.0-linux-x64-duckdb2.tar.gz` e
  `duckdb-firebird-1.5.0-windows-x64-duckdb2.zip`: DuckDB v2.0.1+.

O catálogo da community continua independente desta release do
repositório.
