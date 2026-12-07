# Notas de versão — v1.6.0

Esta versão foi contribuída por **[@fdcastel](https://github.com/fdcastel)
(F.D.Castel)**: o `CREATE DATABASE` pelo `firebird_execute` e a ocultação
de senhas abaixo são trabalho dele. Nosso agradecimento.

As consultas existentes não mudam. O ATTACH padrão continua somente
leitura, e nada é gravado sem que o ATTACH seja aberto com `READ_WRITE`.

## Adicionado

### `CREATE DATABASE` pelo `firebird_execute` (#131)

O `firebird_execute` num ATTACH aberto com `READ_WRITE` agora roda um
comando `CREATE DATABASE`, para uma sessão DuckDB criar outro banco
Firebird:

```sql
SELECT * FROM firebird_execute('fb',
    'CREATE DATABASE ''srv:/data/scratch.fdb'' USER ''APP_ADMIN'' PASSWORD ''secret''');
```

- O banco novo recebe o dialeto SQL do ATTACH; o comando informa o próprio
  servidor, usuário, senha, tamanho de página e conjunto de caracteres.
- Ele **não** faz parte da transação DuckDB: o banco existe assim que a
  chamada retorna, e um `ROLLBACK` não o remove.
- Não aceita `source` nem `batch_size` (roda uma vez).
- Seus erros nunca citam o comando nem a senha, e o log de queries o
  registra como `CREATE DATABASE <statement not logged>`.

## Corrigido

- **Senhas sem aspas também ficam ocultas.** Na v1.5.0, uma senha escrita
  sem aspas em `CREATE USER`, `ALTER USER` ou
  `EXECUTE STATEMENT ... PASSWORD` podia aparecer em `firebird_last_query()`,
  `firebird_query_log()` e nas mensagens de erro; só senhas entre aspas eram
  ocultadas. Agora toda forma é ocultada, lida como o lexer do próprio
  Firebird a lê (#131).
- Assets da release: o pacote Windows para DuckDB v2
  (`-windows-x64-duckdb2.zip`) era marcado para o DuckDB v1.5.6, então o
  DuckDB v2.0.1 se recusava a carregá-lo, desde a v1.3.0. O build agora
  mira o v2.0.1 e falha se a marca estiver errada (#130). Os assets da
  v1.5.0 foram refeitos com a correção.

## Limitação conhecida

As issues abertas do Firebird
[#9227](https://github.com/FirebirdSQL/firebird/issues/9227) e
[#9301](https://github.com/FirebirdSQL/firebird/issues/9301) ainda podem
fazer um scan particionado, e o snapshot de transação, misturar dois
estados confirmados no Firebird 4/5 numa corrida estreita. Isso afeta só
leituras.

## Validação

- Matriz completa de CI Firebird 3/4/5 no DuckDB v1.5.6 e v2.0.1, mais os
  builds Linux e Windows. O `firebird_execute_create_db.test` cria bancos
  em todos os legs Firebird e confere o dialeto, o limite da transação e
  que a senha nunca chega à telemetria nem aos erros.
- Todos os arquivos-fonte passam numa checagem de compilação MinGW (GCC)
  contra o DuckDB v1.5.6, o toolchain do build Windows MinGW do catálogo
  da community.

## Downloads e compatibilidade

Use o pacote compilado para a sua linha do DuckDB:

- `duckdb-firebird-1.6.0-linux-x64.tar.gz` e
  `duckdb-firebird-1.6.0-windows-x64.zip`: DuckDB v1.5.6+.
- `duckdb-firebird-1.6.0-linux-x64-duckdb2.tar.gz` e
  `duckdb-firebird-1.6.0-windows-x64-duckdb2.zip`: DuckDB v2.0.1+.

O catálogo da community continua independente desta release do
repositório.
