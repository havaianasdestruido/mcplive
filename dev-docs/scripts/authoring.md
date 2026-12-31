<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Escrever um script para o MCPLive (Fase 18 / 2.0)

Contrato mínimo para um script entrar na biblioteca do editor e, depois, ser
exposto via MCP sem retrabalho. Baseado no que a Fase 18 já registrou em
[`additions.md`](../../additions.md); quando a infraestrutura `userscripts`
integrar, este documento e `dev-docs/userscripts.md` precisam concordar —
divergência entre os dois é bug de documentação.

## Estrutura

```
data/scripts/<nome>/
  <nome>.py          # ou módulo principal
  manifest.json      # parâmetros, permissões, metadados (obrigatório)
  README.md          # o que faz, parâmetros, exemplos, degradação
  test_<nome>.py     # testes (stdlib; sem rede, sem modelo baixado)
  CMakeLists.txt     # instalação + registro em data/scripts/CMakeLists.txt
  requirements.txt   # só se houver dependência além da stdlib
```

Script do usuário vive na pasta própria dele (descoberta pela infra
`userscripts`), com o mesmo `manifest.json`; script vindo dentro de projeto
**nunca** sombreia script instalado nem auto-executa ao abrir o projeto.

## Manifest (o coração do contrato)

- Cada parâmetro: nome, tipo, padrão, descrição. Os mesmos nomes valem na
  CLI, na UI e na futura tool MCP — renomear parâmetro é quebra de
  compatibilidade, trate como tal.
- Permissões declaradas explicitamente (ler mídia, escrever arquivo, rede,
  baixar modelo…). Declarar não isola: **não é sandbox**. O usuário consente
  vendo a lista, e o grant tem fingerprint — mudou o script/permissão, pede
  consentimento de novo.
- Dependências e backends opcionais declarados, com o comportamento sem
  eles (ver degradação).

## Comportamento

1. **Saída estruturada**: resultado em JSON no stdout (schema versionado,
   ex. `mcplive.track-object/1`) ou arquivo padrão (`.srt`, mídia). Log e
   progresso vão para stderr — stdout poluído quebra quem chama via MCP.
2. **Degradação honesta**: backend/modelo ausente ⇒ plano `blocked` +
   código de saída próprio e distinto (precedente: `auto-captions` usa 3).
   Nunca fabricar saída plausível.
3. **Não tocar o formato**: nada de editar `.kdenlive` na mão. Ou produz
   arquivo importável, ou edita via API com um passo de undo nomeado.
4. **Idempotente onde der**: rodar de novo com os mesmos parâmetros não
   duplica legenda/clipe; se sobrescrever, que seja declarado no manifest
   (e, via MCP, sujeito à confirmação destrutiva do modelo de segurança).
5. **Sem rede escondida**: download de modelo é ação explícita e declarada,
   com origem e tamanho visíveis antes — nada de baixar gigabytes no primeiro
   clique sem avisar (o catálogo de modelos é a Fase 14).

## Checklist para entrar na biblioteca

- [ ] `manifest.json` completo; README com exemplo executável
- [ ] Testes rodando sem rede/GPU/modelo (backend ausente é caso de teste)
- [ ] Entrada em `additions.md` (tipo, por quê, onde, upstream, MCP)
- [ ] Registro no CMake conferido com build de verdade — `add_subdirectory`
      apontando para diretório inexistente já quebrou a árvore uma vez
      (ver aviso em [README.md](README.md))
- [ ] Licença/SPDX nos arquivos novos, no padrão do repositório
