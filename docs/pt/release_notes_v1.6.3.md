# Notas de versão — v1.6.3

**Atualização recomendada** se você filtra colunas texto com uma faixa cujo
limite termina em espaço, ou se usa a extensão no Windows. A v1.6.2 devolvia
linhas erradas sem erro nessa faixa, e no Windows uma instalação padrão do
Firebird não era encontrada. Sem funções ou settings novas; o ATTACH padrão
continua somente leitura.

Obrigado a [@fdcastel](https://github.com/fdcastel) por reportar e corrigir a
regressão das faixas (#145, #147), e a
[@Prussian1870](https://github.com/Prussian1870) por reportar o problema da
biblioteca cliente no Windows (#150).

## Corrigido

### Limites de faixa que terminam em espaço (#145, #147)

A v1.6.2 comparava byte a byte qualquer limite de faixa que termina em espaço
ou tem um byte abaixo do espaço numa coluna `PAD SPACE`. Isso ignorava o
`PAD SPACE` e a collation da coluna:

- `C >= 'abc '` perdia `'abc'`, e em `UNICODE_CI` também `'ABC'`;
- `C < 'abc '`, `C > 'ABC '`, `C <= 'ABC '` e `BETWEEN` também erravam.

Agora só a faixa que o DuckDB faz de um `LIKE 'abc %'` de prefixo
(`C >= 'abc '` com seu par `C < 'abc!'`) é comparada byte a byte, cada limite
quando termina em espaço ou tem um byte abaixo do espaço. Todo outro limite vai
ao Firebird, como na v1.6.1. Um `OR` com esse limite (`C = 'a' OR C > 'x '`)
agora vai inteiro ao Firebird, como os outros `OR`s de comparações desde a
v1.6.2.

### Windows: uma instalação padrão do Firebird é encontrada (#150)

O instalador do Firebird para Windows não põe a pasta dele no `PATH`. Por isso
o `ATTACH` falhava com "Firebird client library not found", a menos que o
`fbclient.dll` estivesse no `PATH`, ao lado do aplicativo ou indicado em
`DUCKDB_FIREBIRD_CLIENT_LIBRARY`. Depois de `fbclient.dll` e `fbclient_ms.dll`,
a extensão agora tenta também
`%ProgramFiles%\Firebird\Firebird_<N>_0\fbclient.dll` para o Firebird 6, 5, 4
e 3, do mais novo ao mais antigo. Quando um `fbclient.dll` existe mas não
carrega (um de 32 bits num processo de 64 bits, ou falta uma DLL de que ele
precisa), o erro agora diz o motivo. `DUCKDB_FIREBIRD_CLIENT_LIBRARY`, quando
definida, continua sendo o único caminho tentado.

## Limites conhecidos

- Uma faixa escrita à mão exatamente como o par do `LIKE` acima, ou que o
  DuckDB reduz a ele, continua com a resposta do `LIKE`. No DuckDB 1.5, um
  `C >= 'p'` sozinho cujo texto termina em U+10FFFF e tem um byte abaixo do
  espaço também é comparado pelo scan.
- Um `LIKE` de prefixo numa coluna `UNICODE`, `UNICODE_CI` ou `UNICODE_CI_AI`
  pode perder ou sobrar linhas, porque o Firebird compara os limites da faixa
  pela collation, que não segue a ordem de code point. Isso é anterior à
  v1.6.2 e está na #149.
- Nestes casos o DuckDB ainda compara texto byte a byte, como na v1.6.2: um
  `OR` entre colunas diferentes, um filtro checado de novo acima de um CTE
  `MATERIALIZED`, e um prefixo de `LIKE` quando os valores gravados têm
  caracteres de controle.

As issues abertas do Firebird
[#9227](https://github.com/FirebirdSQL/firebird/issues/9227) e
[#9301](https://github.com/FirebirdSQL/firebird/issues/9301) ainda podem deixar
um scan particionado, e o snapshot de transação, misturar dois estados
commitados no Firebird 4/5 numa corrida estreita. Isso afeta só leitura.

## Validação

- Matriz completa de CI Firebird 3/4/5 no DuckDB v1.5.6 e v2.0.1, mais builds
  Linux e Windows. O `firebird_scan_filters.test` tem um caso para cada linha
  da tabela da #145; eles falham na v1.6.2.
- As formas de filtro foram comparadas com o `isql` no Firebird 5.
- No Windows, a busca do cliente foi checada com um build local numa pasta sem
  `fbclient.dll` e com o Firebird fora do `PATH`.

## Downloads e compatibilidade

Use o pacote feito para a sua linha do DuckDB:

- `duckdb-firebird-1.6.3-linux-x64.tar.gz` e
  `duckdb-firebird-1.6.3-windows-x64.zip`: DuckDB v1.5.6+.
- `duckdb-firebird-1.6.3-linux-x64-duckdb2.tar.gz` e
  `duckdb-firebird-1.6.3-windows-x64-duckdb2.zip`: DuckDB v2.0.1+.

O catálogo community continua independente deste release do repositório.
