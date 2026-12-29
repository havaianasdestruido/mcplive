<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Branding: manter `kdenlive` ou renomear para `mcplive`? (Fase 7)

Decisão pendente nº 1 do `PLAN.md` (§13), adiada de propósito até aqui:
"manter até a Fase 7". Este documento fecha a análise. **Nenhum rename foi
feito no código** — isto é a decisão e, se um dia for o caso, o plano.

## Recomendação (resumo)

**Manter o binário `kdenlive`, o app-id `org.kde.kdenlive` e os diretórios
de configuração do upstream. A identidade `mcplive` vive onde ela já vive
hoje e onde ela importa: nome do repositório/fork, `serverInfo.name` do
MCP, documentação, README e — quando houver release própria — nome do
pacote/artefato (`mcplive-<versão>-...AppImage`), não do executável.**

Em uma frase: o fork se apresenta como mcplive para quem o procura, mas
continua sendo "um Kdenlive" para o sistema operacional, para o formato de
projeto e para o rebase. Renomear o binário compra identidade cosmética e
paga com diff permanente contra o upstream, quebra de coexistência e risco
de trademark — exatamente o oposto do que as Fases 8–10 precisam (projeto
`.kdenlive` que abre no upstream normal).

Revisitar só se uma destas condições virar verdade:

1. O fork passar a ter releases públicas regulares com usuários que **não**
   têm o Kdenlive upstream instalado (aí o nome do binário vira suporte).
2. O upstream recusar a proposta MCP (a14) **e** o fork decidir virar
   produto independente de longo prazo, aceitando divergência permanente.
3. Alguém do KDE pedir explicitamente a diferenciação (ver trademark).

Mesmo nesses casos, o rename é o plano da seção final — executável em
etapas, sem big-bang.

## Estado atual (verificado no código, 29/12/2026)

O que já é `mcplive`:

- Repositório `havaianasdestruido/mcplive`, `PLAN.md`, `additions.md`,
  `dev-docs/mcp/*`.
- MCP: `serverInfo.name`/`title` = `mcplive`
  (`src/mcp/protocol/protocol.cpp`), resources `mcplive://...`, env
  `MCPLIVE_MCP_TOKEN`/`MCPLIVE_MCP_ROOTS`, log de auditoria
  `[mcplive] info: mcplive MCP audit: ...`.
- Cliente MCP configura `"mcplive": {"command": "kdenlive", "args":
  ["--mcp"]}` — o nome que o usuário vê no cliente já é mcplive.

O que continua `kdenlive` (upstream, intocado):

| Superfície | Onde | Valor atual |
|---|---|---|
| Binário | `src/CMakeLists.txt` (`qt_add_executable(kdenlive ...)`) | `kdenlive` (+ `kdenlive_render`) |
| Projeto CMake | `CMakeLists.txt` | `project(Kdenlive ...)`, `KDENLIVE_VERSION` |
| KAboutData | `src/main.cpp` | component `kdenlive`, display `Kdenlive`, org domain `kde.org`, homepage `kdenlive.org`, bugs `bugs.kde.org` |
| Desktop file | `data/org.kde.kdenlive.desktop` | `Exec=kdenlive %F`, `Icon=kdenlive`, `StartupWMClass=kdenlive`, `X-DBUS-ServiceName=org.kde.kdenlive` |
| AppStream | `data/org.kde.kdenlive.appdata.xml` | id `org.kde.kdenlive` |
| MIME | `data/org.kde.kdenlive.xml`, desktop | `application/x-kdenlive` (`.kdenlive`) |
| Ícones | `data/icons/*-apps-kdenlive.png`, `:/pics/kdenlive.png` | logo upstream |
| Config | KConfig (`kdenliverc`, variante `kdenlive-<pacote>rc` em `src/main.cpp`), `src/kdenlivesettings.kcfg` | `~/.config/kdenliverc` |
| i18n | `KLocalizedString::setApplicationDomain("kdenlive")` | catálogos upstream |
| UI | `src/kdenliveui.rc`, `data/kdenlive.notifyrc` | arquivos upstream |
| Socket de render | `src/render/renderserver.cpp`, reusado em `src/mcp/tools/render_tools.cpp` | `org.kde.kdenlive-<pid>` |
| Empacotamento upstream | `packaging/flatpak`, `packaging/snap`, scripts `kdenlive-*.sh` | ids upstream |

## Análise por superfície

### Binário (`kdenlive` → `mcplive`)

- **A favor:** `mcplive --mcp` na config do cliente é autoexplicativo;
  evita a pergunta "instalei o fork ou o upstream?" no `which`.
- **Contra:** todo script, tutorial, `.desktop`, associação de arquivo e
  integração que chama `kdenlive` passa a apontar para o outro programa
  (ou para nada). O `kdenlive_render` irmão também teria que mudar (o
  render MCP já resolve setting → binário irmão → PATH; renomear os dois
  dobra a superfície). E o diff toca `src/CMakeLists.txt` e instaladores
  que o upstream mexe com frequência.
- **Meio-termo barato (recomendado se a confusão aparecer):** instalar um
  **symlink/wrapper `mcplive` → `kdenlive`** no pacote do fork. Um arquivo
  a mais no empacotamento, zero diff em código upstream, e a config do
  cliente pode usar `"command": "mcplive"`. O binário real continua
  `kdenlive`, então `argv[0]`-dependências (KAboutData, config) não mudam.

### App-id / desktop / AppStream (`org.kde.kdenlive`)

- É a identidade perante o sistema: associação `.kdenlive`, ícone no dock,
  `StartupWMClass`, serviço D-Bus, listagem em loja (Flathub/AppStream).
- Manter = **não coexiste** com o upstream instalado: um sobrescreve o
  outro (mesmo `.desktop`, mesmo ícone, mesmo config). Para o dono do fork
  testando os dois lado a lado — inclusive o aceite das Fases 8–10, que é
  abrir o projeto no upstream — isso é atrito real hoje.
- Renomear para algo como `io.github.havaianasdestruido.mcplive` resolve a
  coexistência e é **pré-requisito** de qualquer publicação em loja
  (Flathub exige id próprio e não aceita `org.kde.*` de terceiros).
- Custo: novo `.desktop` + `.appdata.xml` + ícones com novo nome +
  `setDesktopFileName` + `X-DBUS-ServiceName`. São arquivos de dados,
  majoritariamente **novos** (não editam lógica upstream), mas o
  `data/CMakeLists.txt` passa a divergir.
- **Veredito:** é a única peça do rename com benefício funcional claro, e
  só quando houver pacote distribuível (a11/a12). Fazer junto com o
  primeiro release público, não antes — e mesmo assim dá para manter o
  binário `kdenlive` por trás do novo app-id (`Exec=kdenlive` num desktop
  `io.github...mcplive` é válido, só incomum).

### Ícone/logo

- O logo atual é arte do projeto Kdenlive (créditos no KAboutData: Farid
  Abdelnour, Nara Oliveira). Usar o mesmo ícone num produto chamado
  mcplive confunde e, dependendo da licença da arte (não verificada aqui —
  ver "não verificado"), pode nem ser permitido fora do contexto upstream.
- Sem rename, manter o ícone é o comportamento esperado de um fork que se
  apresenta como Kdenlive modificado. Com rename/app-id novo, ícone
  próprio vira obrigatório na prática — e é trabalho de design, não de
  código. Não bloquear a Fase 7 nisso.

### Diretórios de config/dados

- Hoje o fork lê/escreve o mesmo `~/.config/kdenliverc` e os mesmos dados
  do upstream. Isso é **recurso**, não bug, para o fluxo atual: settings,
  presets de render, layouts e o venv de speech-to-text configurados num
  valem no outro; o aceite "abre no upstream" fica trivial.
- O risco é o inverso: setting novo do fork (ex.: `mcpEnabled`) gravado no
  rc compartilhado é ignorado pelo upstream (KConfig tolera chave
  desconhecida) — inofensivo. Já um setting upstream com semântica mudada
  pelo fork contaminaria o outro; regra: **o fork só adiciona chaves,
  nunca muda o significado de chave existente** (vale independente de
  branding, e já é a prática das Fases 0–6).
- Renomear config (`mcpliverc`) isola, mas quebra a ponte acima e exige
  migração/importação de settings para não parecer "perdi tudo". Só faz
  sentido junto com app-id novo e release público.

### Compatibilidade de projeto (`.kdenlive`)

- **Intocável em qualquer cenário.** As Fases 8–10 têm como aceite o
  arquivo abrir no Kdenlive upstream normal; o MIME
  `application/x-kdenlive`, a extensão e o XML do projeto não mudam nem
  com rename total. O que o fork grava a mais (`kdenlive:mcp_id`) já foi
  desenhado para ser ignorado pelo upstream.
- Consequência: mesmo um "mcplive renomeado" continua salvando
  `.kdenlive`. Isso por si só mostra que o rename é de casca, não de
  formato — e casca é onde o custo de rebase mora.

### Custo de rebase

- A estratégia das Fases 0–6 foi mudança aditiva (`src/mcp/`, hooks
  pequenos) justamente para o rebase ser barato; o `PLAN.md` lista
  "fork divergindo até virar peso morto" como risco e a mitigação é essa.
- Rename espalha diff por arquivos quentes do upstream: `src/main.cpp`
  (KAboutData, domínio i18n, config name), `CMakeLists.txt` raiz e
  `src/CMakeLists.txt`, `data/CMakeLists.txt`, `.desktop`, appdata,
  `kdenliveui.rc`, notifyrc, scripts de empacotamento. Cada release
  upstream vira conflito potencial nesses arquivos — para sempre, em
  troca de cosmética.
- O symlink `mcplive` e o nome do artefato de release dão ~90% da
  identidade visível com ~0% desse custo.

### Trademark / KDE

- Kdenlive é um projeto KDE; "KDE" e os nomes/ícones dos projetos são
  marcas da KDE e.V. A licença do código (GPL-3.0, ver `COPYING` e
  `LICENSES/`) permite fork e redistribuição, mas **não** concede a marca:
  distribuir um binário chamado `kdenlive`, com ícone e app-id
  `org.kde.kdenlive`, de forma que pareça o produto oficial, é o cenário
  clássico que políticas de trademark de projetos livres pedem para
  evitar. (Isto é leitura geral, não parecer jurídico; a política exata
  não foi consultada nesta análise — ver "não verificado".)
- Na prática, enquanto o fork é pessoal/sem release público, o risco é
  baixo e o comportamento é o de qualquer fork local. **Se houver release
  público**, a diferenciação mínima defensável é: nome do artefato e da
  página do projeto como mcplive, deixar explícito "fork não-oficial do
  Kdenlive, sem afiliação com o KDE", não usar `org.kde.*` como id de
  loja, e apontar bugs do fork para o repositório do fork (hoje o
  KAboutData manda para `bugs.kde.org` — num release público isso geraria
  bug report de MCP no tracker errado; é o item mais urgente desta lista
  se um dia publicar).
- Paradoxo útil: renomear **reduz** risco de trademark e **aumenta**
  custo de rebase. O meio-termo (artefato mcplive + disclaimer + app-id
  próprio só no pacote) captura a maior parte da redução de risco sem o
  custo permanente.

## Decisão registrada

1. Binário, app-id, config, MIME, ícone: **manter upstream** por ora.
2. Identidade mcplive: repo, MCP `serverInfo`, docs, README (a07) e nome
   de artefato de release quando existir.
3. Se a confusão "qual kdenlive é esse?" aparecer no uso real, adicionar
   symlink/wrapper `mcplive` no empacotamento (a11/a12), sem tocar código.
4. Gatilhos para revisitar: release público regular, recusa upstream +
   produto independente, ou pedido do KDE. Aí executar o plano abaixo.

## Plano de rename (se um dia for o caso)

Em etapas independentes, cada uma mergeável e reversível sozinha; parar
em qualquer etapa é um estado válido:

1. **Artefato e disclaimer** (zero código): releases nomeados
   `mcplive-<versão>-<plataforma>`, README/página com "fork não-oficial
   do Kdenlive". Symlink `mcplive` → `kdenlive` no pacote.
2. **App-id próprio no pacote**: `io.github.havaianasdestruido.mcplive`
   (`.desktop` + appdata + ícones renomeados como arquivos novos em
   `data/`, instalados só no build do fork via opção CMake
   `MCPLIVE_BRANDING=ON`, default OFF para o diff ficar atrás de flag).
   `Exec=` ainda pode ser `kdenlive`.
3. **About/bugs**: KAboutData com display name mcplive, homepage e bug
   tracker do fork, mantendo créditos/autores upstream e a menção
   "baseado no Kdenlive". Atrás da mesma flag.
4. **Config isolada com migração**: `mcpliverc` + importação única do
   `kdenliverc` existente na primeira execução (nunca apagar o original).
   Só depois da etapa 2, para não isolar quem ainda usa os dois.
5. **Binário** (último, opcional): `OUTPUT_NAME mcplive` atrás da flag,
   `kdenlive_render` → idem, mantendo symlink `kdenlive` por uma ou duas
   releases para scripts existentes. Nunca renomear MIME/extensão do
   projeto.
6. **Ícone próprio** quando houver arte; até lá, ícone upstream só
   enquanto o produto se apresentar como Kdenlive modificado.

Cada etapa entra no `additions.md`? Não — branding não é transição/efeito;
o registro é este documento + `PLAN.md` §13. O que **não** muda em etapa
nenhuma: formato `.kdenlive`, `kdenlive:mcp_id`, e a regra de só adicionar
chaves de config.

## Não verificado / limites desta análise

- Política de trademark exata da KDE e.V. e licença específica da arte do
  logo/ícones: não consultadas; a seção de trademark é orientação geral,
  não parecer jurídico. Antes de release público, ler a política oficial
  e, se preciso, perguntar ao KDE.
- Comportamento de lojas (Flathub/Snap) quanto a id e nome: afirmado pelo
  conhecimento geral das regras públicas, não testado com submissão real
  (isso é território de a11/a12).
- Coexistência lado a lado não foi testada nesta máquina (só há o build do
  fork); a afirmação é por construção — mesmo `.desktop`/config/ícone
  implicam sobrescrita.
- Nenhum código foi renomeado ou compilado para este documento; os caminhos
  e valores da tabela foram conferidos por grep na cópia da Fase 7.
