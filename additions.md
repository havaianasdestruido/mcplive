<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Additions — o que o fork ganhou além do Kdenlive upstream

Registro pedido pelo Pato em 28/12/2026: tudo que for implementado de novo
no fork **fora da relação MCP** — transição, efeito, composição, título,
gerador, o que for — entra aqui, com a fase/motivo e o estado de
compatibilidade do arquivo `.kdenlive` com o Kdenlive upstream normal
(regra das Fases 8–10: o projeto entregue tem que abrir no upstream;
adição que quebra isso precisa de fallback/degradação documentado aqui).

Formato de cada entrada:

## <nome> (Fase N, data)
- **Tipo:** transição | efeito | composição | título | outro
- **Por quê:** qual vídeo/necessidade pediu
- **Onde:** arquivos/commits
- **Upstream:** abre no Kdenlive normal? degrada como? (efeito desconhecido
  é ignorado? vira placeholder? precisa de bake?)
- **MCP:** exposto em qual tool/catálogo (se aplicável)

---

## Render sem legendas — `RenderRequest::setDisableSubtitles` (Fase 13 a10, 30/12/2026)
- **Tipo:** outro (opção de render fora do MCP, exposta via MCP)
- **Por quê:** paridade GUI×MCP da exportação: a GUI só tinha queimar
  (padrão) ou embutir em mkv; faltava exportar sem legenda sem apagar as
  cues do projeto.
- **Onde:** `src/render/renderrequest.{h,cpp}` (setter + reuso de
  `KdenliveDoc::disableSubtitles` no snapshot), exposto em
  `src/mcp/tools/render_tools.cpp` como `export.subtitles=none`.
- **Upstream:** não altera o formato `.kdenlive`; só desliga o filtro
  `avfilter.subtitles` na cópia snapshot do render. Projeto abre e
  renderiza no Kdenlive normal sem degradação.
- **MCP:** tool `render`, `export.subtitles` (`burn|embed|none`).

## auto-captions — legendas automáticas com Whisper (Fase 18, 29/12/2026)
- **Tipo:** outro (script Python do editor)
- **Por quê:** biblioteca de scripts configuráveis/documentados da Fase 18;
  gerar legenda automática de um clipe sem sair do editor/MCP.
- **Onde:** `data/scripts/auto-captions/` (`auto_captions.py`,
  `manifest.json`, `README.md`, testes) + registro em
  `data/scripts/CMakeLists.txt`.
- **Upstream:** não altera o formato `.kdenlive`; produz `.srt` padrão +
  plano JSON, importáveis no Kdenlive normal. Sem backend Whisper
  instalado, degrada honestamente: plano `blocked`, nenhum SRT inventado,
  saída 3.
- **MCP:** ainda não exposto como tool; o `manifest.json` declara os
  parâmetros para a futura exposição com os mesmos nomes/padrões.

## split-scenes — dividir vídeo em cenas (Fase 18, 29/12/2026)
- **Tipo:** outro (script Python da biblioteca da Fase 18)
- **Por quê:** biblioteca de scripts prontos dentro do editor, com
  parâmetros configuráveis e documentação; este detecta cortes de cena
  via score `scene` do FFmpeg e divide o vídeo em um arquivo por cena.
- **Onde:** `data/scripts/split-scenes/` (`split_scenes.py`,
  `manifest.json`, `README.md`, `test_split_scenes.py`, `CMakeLists.txt`)
  + registro em `data/scripts/CMakeLists.txt`. Stdlib apenas; chama
  `ffmpeg`/`ffprobe` externos; lista de cenas sai como JSON no stdout.
- **Upstream:** não toca o formato `.kdenlive` — é um script standalone
  que lê um arquivo de vídeo e escreve arquivos novos. Projeto abre no
  Kdenlive normal sem nenhuma degradação; as cenas geradas são mídia
  comum importável em qualquer editor.
- **MCP:** ainda não exposto; a CLI + JSON no stdout + `manifest.json`
  foram desenhados para a camada MCP/editor chamar com os mesmos
  parâmetros quando a Fase 18 ligar os scripts na UI/MCP.

## Scripts do usuário — descoberta/manifest/permissões (Fase 18, 29/12/2026)
- **Tipo:** outro (infraestrutura de scripts Python no editor)
- **Por quê:** Fase 18 — scripts do usuário com pasta própria, parâmetros
  configuráveis documentados e permissões declaradas, chamáveis na UI e via MCP.
- **Onde:** `data/scripts/userscripts/` (módulo de referência
  `mcplive_userscripts.py`, exemplo `hello-mcplive`, testes), doc em
  `dev-docs/userscripts.md`.
- **Upstream:** não toca o formato `.kdenlive`; projeto abre no Kdenlive
  normal sem degradação (script só edita via API, com undo).
- **MCP:** ainda não exposto; descoberta/validação/permissões foram desenhadas
  para a camada MCP reutilizar os mesmos parâmetros do manifest.
- **Segurança:** permissão declarada não é sandbox (Python in-process);
  consentimento informado, fingerprint de grant, script de projeto nunca
  sombreia/auto-executa. Detalhe na doc.

## track-object — seguir mão/objeto (Fase 18, 29/12/2026)
- **Tipo:** outro (script Python da biblioteca da Fase 18)
- **Por quê:** reenquadrar/pendurar overlay seguindo mão/objeto, pedido do
  Pato na Fase 18 (scripts configuráveis e documentados dentro do editor).
- **Onde:** `data/scripts/track-object/` (`track_object.py`, `manifest.json`
  com todos os parâmetros, `README.md`, `test_track_object.py`,
  `requirements.txt`, `CMakeLists.txt`) + registro em
  `data/scripts/CMakeLists.txt`. Backends: MediaPipe (mão, opcional),
  OpenCV CSRT/KCF/MOSSE (opcional) e template matching NCC embutido
  (numpy + ffmpeg). Saída JSON `mcplive.track-object/1` com keyframes
  normalizados/pixel, segmentos de visibilidade e string de animated
  rect MLT/Kdenlive.
- **Upstream:** não altera o formato `.kdenlive`; os keyframes gerados são
  rect animado comum, que abre e renderiza no Kdenlive normal. Sem os
  pacotes opcionais, degrada para o backend template.
- **MCP:** ainda não exposto; o `manifest.json` declara os mesmos
  parâmetros para UI e MCP consumirem igual (integração pendente).

## Runner de scripts Python no editor (Fase 18, 30/12/2026)
- **Tipo:** outro (infraestrutura de scripts Python no editor)
- **Por quê:** Fase 18 — scripts configuráveis/documentados dentro do
  editor, chamáveis na UI e via MCP com os mesmos parâmetros.
- **Onde:** `src/scripts/scriptrunner.{h,cpp}` + `add_subdirectory(scripts)`.
- **Upstream:** não toca o formato `.kdenlive`; sem sandbox (script roda
  com os privilégios do usuário) e sem aplicar nada na timeline por si só.
- **MCP:** exposto pela tool `scripts` (a02), que tem descoberta própria.

## Diálogo de scripts Python (Fase 18, 30/12/2026)
- **Tipo:** outro (UI de scripts Python no editor)
- **Por quê:** Fase 18 — listar/rodar scripts com formulário gerado do
  manifesto, log ao vivo e aplicar o plano como um passo de undo.
- **Onde:** `src/scripts/scriptsdialog.{h,cpp}` (sobre o runner a01).
- **Upstream:** não toca o formato `.kdenlive`.
- **MCP:** não; mesmos parâmetros do manifesto que a tool `scripts`.
- **Pendente:** ação de menu/`kdenliveui.rc` e `ApplyFunction` ainda não
  ligados — o diálogo compila na árvore, mas não é alcançável pela UI.
## cut-silences — cortar silêncios (Fase 18, 30/12/2026)
- **Tipo:** outro (script Python da biblioteca da Fase 18)
- **Por quê:** biblioteca de scripts prontos dentro do editor, com parâmetros configuráveis e documentação; este detecta silêncios e emite plano de cortes com respiro assimétrico.
- **Onde:** `data/scripts/cut-silences/` (`script.py`, `manifest.json`, `README.md`, `CMakeLists.txt`) + registro em `data/scripts/CMakeLists.txt`. Stdlib apenas; detecção via `ffmpeg silencedetect`.
- **Upstream:** não toca o formato `.kdenlive`; emite plano JSON dry-run e quem aplica é o runner/MCP como edição comum com undo, então o projeto abre no Kdenlive normal sem degradação.
- **MCP:** ainda não exposto como tool; o `manifest.json` declara os parâmetros para UI/MCP consumirem igual.

## reframe-face — reenquadrar seguindo rosto (Fase 18, 30/12/2026)
- **Tipo:** outro (script Python da biblioteca da Fase 18)
- **Por quê:** biblioteca de scripts da Fase 18; reenquadrar vídeo (ex.: vertical) seguindo o rosto detectado, com suavização e keyframes de recorte.
- **Onde:** `data/scripts/reframe-face/` (`reframe_face.py`, `manifest.json`, `README.md`, `test_reframe_face.py`, `CMakeLists.txt`) + registro em `data/scripts/CMakeLists.txt`.
- **Upstream:** não toca o formato `.kdenlive`; emite plano JSON dry-run e quem aplica é o runner/MCP como edição comum com undo, então o projeto abre no Kdenlive normal sem degradação.
- **MCP:** ainda não exposto como tool; o `manifest.json` declara os parâmetros para UI/MCP consumirem igual.

## cut-on-beat — cortar no ritmo (Fase 18, 30/12/2026)
- **Tipo:** outro (script Python da biblioteca da Fase 18)
- **Por quê:** biblioteca de scripts da Fase 18; gerar pontos de corte nos beats da música com parâmetros de compasso/offset configuráveis.
- **Onde:** `data/scripts/cut-on-beat/` (`script.py`, `manifest.json`, `README.md`, `CMakeLists.txt`) + registro em `data/scripts/CMakeLists.txt`. Stdlib apenas; mesma detecção de beats do MCP `media_analyze`.
- **Upstream:** não toca o formato `.kdenlive`; emite plano JSON dry-run e quem aplica é o runner/MCP como edição comum com undo, então o projeto abre no Kdenlive normal sem degradação.
- **MCP:** ainda não exposto como tool; o `manifest.json` declara os parâmetros para UI/MCP consumirem igual.

## normalize-loudness — normalizar loudness (LUFS) (Fase 18, 30/12/2026)
- **Tipo:** outro (script Python da biblioteca da Fase 18)
- **Por quê:** biblioteca de scripts da Fase 18; medir LUFS/true-peak por clipe e planejar ganho constante até o alvo (presets YouTube/podcast/broadcast) sem compressão silenciosa.
- **Onde:** `data/scripts/normalize-loudness/` (`normalize_loudness.py`, `manifest.json`, `README.md`, exemplo, `CMakeLists.txt`) + registro em `data/scripts/CMakeLists.txt`. Stdlib apenas; medição via `ffmpeg loudnorm`.
- **Upstream:** não toca o formato `.kdenlive`; emite plano JSON dry-run e quem aplica é o runner/MCP como edição comum com undo, então o projeto abre no Kdenlive normal sem degradação.
- **MCP:** ainda não exposto como tool; o `manifest.json` declara os parâmetros para UI/MCP consumirem igual.

## organize-bin — organizar o bin (Fase 18, 30/12/2026)
- **Tipo:** outro (script Python da biblioteca da Fase 18)
- **Por quê:** biblioteca de scripts da Fase 18; planejar a organização da mídia do bin (agrupar/renomear) em dry-run, sem nunca sobrescrever arquivo.
- **Onde:** `data/scripts/organize-bin/` (`organize_bin.py`, `manifest.json`, `README.md`, `test_organize_bin.py`, `CMakeLists.txt`) + registro em `data/scripts/CMakeLists.txt`.
- **Upstream:** não toca o formato `.kdenlive`; emite plano JSON dry-run e quem aplica é o runner/MCP como edição comum com undo, então o projeto abre no Kdenlive normal sem degradação.
- **MCP:** ainda não exposto como tool; o `manifest.json` declara os parâmetros para UI/MCP consumirem igual.

## _template + exemplos de scripts (Fase 18, 30/12/2026)
- **Tipo:** outro (script Python da biblioteca da Fase 18)
- **Por quê:** Fase 18: modelo comentado e exemplos para escrever script da biblioteca/do usuário com parâmetros, plano dry-run e transação com um undo.
- **Onde:** `data/scripts/_template/` (`script.py`, `README.md`, `CMakeLists.txt`) + registro em `data/scripts/CMakeLists.txt`; guia em `dev-docs/scripts/examples.md` (contrato proposto + 3 exemplos completos).
- **Upstream:** não toca o formato `.kdenlive`; é modelo/documentação, sem efeito em projeto.
- **MCP:** contrato proposto (`script_run` é nome proposto); confirmar nomes finais contra o host implementado.
## Pexels stock (foto/vídeo) BYOK (Fase 17, 30/12/2026)
- **Tipo:** outro (provider de mídia online)
- **Por quê:** Fase 17 — buscar clipe/foto stock com licença clara sem sair
  do editor/MCP, usando a API oficial do Pexels.
- **Onde:** `data/resourceproviders/pexels_{photo,video}.json` (BYOK),
  `src/onlineresources/providerkeys.{hpp,cpp}` (resolução da chave do
  usuário: env `MCPLIVE_PEXELS_API_KEY` ou grupo `[OnlineResourcesKeys]`
  do config; base compartilhada pelas fatias a02–a04),
  `src/onlineresources/pexelsprovider.{hpp,cpp}` (licença/hosts/crédito),
  hooks em `providermodel.{hpp,cpp}`. A chave embutida que o upstream
  trazia para o Pexels foi removida: sem chave do usuário, sem busca.
- **Upstream:** não altera o formato `.kdenlive`; a chave nunca entra no
  projeto nem em log. Crédito vai na property `kdenlive:credit` (a16),
  ignorada pelo upstream.
- **MCP:** ainda não exposto; desenhado para `media_search`/`media_download`
  (a10) reusarem o mesmo provider e o mesmo crédito.

## Pixabay stock (foto/vídeo) BYOK (Fase 17, 30/12/2026)
- **Tipo:** outro (provider de mídia online)
- **Por quê:** Fase 17 — segunda fonte stock com licença clara, API oficial
  do Pixabay, chave do próprio usuário.
- **Onde:** `data/resourceproviders/pixabay_{photo,videos}.json` (BYOK,
  `safesearch=true`, `cacheTtlSeconds: 86400`),
  `src/onlineresources/pixabayprovider.{hpp,cpp}` e cache de busca
  orientado por configuração em `providermodel.{hpp,cpp}`. A chave
  embutida que o upstream trazia para o Pixabay foi removida.
- **Termos:** respostas cacheadas por 24h (exigência da API; nome/conteúdo
  do cache sem a chave), sem hotlink permanente — baixar para arquivo
  local (a08). A chave vai na query string (única forma da API), então
  URL de requisição nunca é logada.
- **Upstream:** não altera o formato `.kdenlive`; crédito na property
  `kdenlive:credit` (a16), ignorada pelo upstream.
- **MCP:** ainda não exposto; `media_search`/`media_download` (a10) devem
  reusar o mesmo cache de 24h.

## Shutterstock stock (foto/vídeo) — busca + licença do usuário (Fase 17, 30/12/2026)
- **Tipo:** outro (provider de mídia online paga)
- **Por quê:** Fase 17 — stock comercial com licença conferida, sem baixar
  nada sem licenciar.
- **Onde:** `data/resourceproviders/shutterstock_{photo,video}.json`
  (busca oficial v2, token OAuth do usuário via
  `MCPLIVE_SHUTTERSTOCK_TOKEN`/`[OnlineResourcesKeys]`, **sem
  downloadUrl**: resultado é preview com marca d'água) e
  `src/onlineresources/shutterstockprovider.{hpp,cpp}` (montagem dos
  pedidos `POST /v2/{images,videos}/licenses[/{id}/downloads]`, parse
  defensivo e trava `canDownload` — só asset licenciado na assinatura
  de API do usuário, host `*.shutterstock.com`, https).
- **Upstream:** não altera o formato `.kdenlive`; crédito na property
  `kdenlive:credit` (a16) com atribuição `unknown` até o usuário
  confirmar os termos (standard × editorial) da licença comprada.
- **MCP:** ainda não exposto; `media_download` (a10/a08) deve exigir
  confirmação explícita antes de licenciar (consome a assinatura do
  usuário) e nunca baixar o preview.

## Openverse/Wikimedia (imagem/áudio CC) (Fase 17, 30/12/2026)
- **Tipo:** outro (provider de mídia online)
- **Por quê:** Fase 17 — acervo aberto (Wikimedia Commons, Flickr etc.)
  com licença/autor por item; Openverse não tem vídeo.
- **Onde:** `data/resourceproviders/openverse_{image,audio}.json` (API
  oficial v1, filtro padrão `license=cc0,pdm,by,by-sa` — uso comercial
  e modificação permitidos — e `mature=false`; BYOK opcional: token do
  app registrado do usuário via `MCPLIVE_OPENVERSE_TOKEN`/
  `[OnlineResourcesKeys]`, busca anônima com limite apertado sem ele) e
  `src/onlineresources/openverseprovider.{hpp,cpp}` (nome/força da
  licença CC por item, trava de host https sem IP privado/localhost,
  fluxo OAuth2 client-credentials do usuário).
- **Upstream:** não altera o formato `.kdenlive`; crédito na property
  `kdenlive:credit` (a16) com a licença do item. Openverse não verifica
  licenças: a página de origem (`foreign_landing_url`) fica registrada.
- **MCP:** ainda não exposto; `media_search`/`media_download` (a10/a08)
  devem manter filtro de licença, caps de tamanho/tipo e checagem de
  redirect, pois o arquivo vem do host da fonte original.

## Bing — só descoberta via Microsoft Web IQ, sem download (Fase 17, 30/12/2026)
- **Tipo:** outro (decisão de produto/licença + núcleo puro de referência)
- **Por quê:** as Bing Search APIs clássicas foram aposentadas em
  11/08/2025 (instâncias desligadas, sem cadastro novo) e scraping do
  bing.com é proibido. A rota oficial atual, Microsoft Web IQ, é API de
  grounding/descoberta: imagem sem licença/autor e sem filtro de licença,
  vídeo apontando para a página, termos proibindo cachear/armazenar o
  conteúdo e usar as imagens/vídeos dos resultados em saída/derivados.
  Resultado de busca não licencia nada.
- **Onde:** `src/onlineresources/bingprovider.{hpp,cpp}` (monta o POST
  oficial `api.microsoft.ai/v3/search/{images,videos}` com BYOK
  `MCPLIVE_WEBIQ_API_KEY`/`[OnlineResourcesKeys]`, `safeSearch=strict`,
  parse defensivo com `downloadUrl` sempre vazio e
  `isAllowedDownloadUrl()` sempre falso) e o exemplo não-instalado
  `data/resourceproviders/bing_webiq.json.example` (fora do CMakeLists).
  Nenhum provider Bing ativo na GUI.
- **Upstream:** não altera o formato `.kdenlive`. Só entra crédito
  `kdenlive:credit` (a16) de arquivo que o usuário obteve na página de
  origem após conferir a licença lá (`verifiedCreditJson` exige licença
  verificada e atribuição diferente de `unknown`).
- **MCP:** nenhuma tool baixa do Bing. Se um dia houver busca de
  referência, é transiente (sem cache), com link de origem visível e
  custo por chamada na conta Azure do usuário (US$ 7/1k).

## Yahoo — sem API oficial; só busca manual no navegador (Fase 17, 30/12/2026)
- **Tipo:** outro (decisão de produto/licença + núcleo puro mínimo)
- **Por quê:** o Yahoo descontinuou suas APIs de busca (BOSS) em
  31/03/2016 e nunca lançou substituta pública; os resultados dele vêm
  do índice do Bing (aliança Microsoft–Yahoo). O que se vende como
  "Yahoo Search API" é serviço SERP de terceiro lendo a página pública
  de resultados — scraping por procuração, proibido nesta fase. Filtro
  de licença na UI do Yahoo é filtro de busca, não concessão de licença.
- **Onde:** `src/onlineresources/yahooprovider.{hpp,cpp}` apenas:
  `isOfficialApiAvailable()` falso, `manualSearchUrl()` monta a URL de
  busca de imagens/vídeos para abrir no navegador do usuário após clique
  explícito (o app nunca busca essa URL), `isAllowedDownloadUrl()` sempre
  falso. Nenhum provider Yahoo, nenhum campo de chave, nenhum SERP.
- **Upstream:** não altera o formato `.kdenlive`. Crédito
  `kdenlive:credit` (a16) só de arquivo obtido na página de origem com
  licença conferida lá (`verifiedCreditJson`, mesma trava da a06).
- **MCP:** nenhuma tool busca/baixa do Yahoo; no máximo devolve a URL
  manual para o usuário abrir, rotulada como busca manual sem licença.

## Download seguro de mídia online — licença antes, SSRF guard, crédito (Fase 17, 30/12/2026)
- **Tipo:** outro (infraestrutura de download dos providers online)
- **Por quê:** Fase 17 — baixar o asset escolhido para arquivo local e
  importar no bin sem transformar busca em vetor de SSRF nem baixar sem
  licença (resultado de buscador e preview com marca d'água nunca baixam).
- **Onde:** `src/onlineresources/mediadownload.{hpp,cpp}` —
  `validate()` puro (licença verificada/licenciada/confirmada + crédito
  `kdenlive:credit` a16 obrigatórios antes de rede/disco; https sem
  userinfo/porta estranha; allowlist exata de host do provider ou host
  público https sem localhost/IP literal/codificado; destino existente
  dentro de allowed-root com symlink resolvido; nome saneado, extensão
  por tipo, SVG recusado, sem sobrescrever; caps por tipo) e
  `Downloader` QNAM (redirect manual revalidado a cada salto, sem
  downgrade https, auth removida cross-host, progresso/cancelamento,
  timeout de inatividade, escrita em `.part`, sniff dos primeiros bytes
  e rename atômico; falha/cancelamento apaga o parcial).
- **Upstream:** não altera o formato `.kdenlive`; o arquivo baixado é
  mídia comum e o crédito vai na property ignorada pelo upstream.
  Chaves/URLs nunca são logadas; headers aceitos só
  `Authorization`/`x-apikey` do próprio usuário.
- **MCP:** `media_download` (a10) deve chamar `validate()` com as roots
  de `MCPLIVE_MCP_ROOTS`, exigir confirmação da a09 quando a licença for
  unknown/paga e carimbar o crédito emitido em `finished()` no clip do bin.

## Política de licença de mídia online — allow/confirm/deny (Fase 17, 30/12/2026)
- **Tipo:** outro (política pura entre busca e download)
- **Por quê:** Fase 17 — licença conferida antes de baixar, com
  confirmação explícita quando unknown/paga/NC e recusa quando não há
  licença (buscador), é preview não licenciado (Shutterstock) ou a
  licença proíbe derivativos (CC ND num editor).
- **Onde:** `src/onlineresources/licensepolicy.{hpp,cpp}` —
  `assess()` por provider/evidência (Pexels/Pixabay `appreciated`;
  CC0/PDM sem crédito; CC BY/BY-SA crédito obrigatório, SA avisa;
  NC pede confirmação de uso não comercial; ND recusa; Shutterstock
  só após licenciar na conta do usuário, editorial com crédito e
  confirmação; Google/Bing/Yahoo recusam sem licença verificada pelo
  usuário na origem; desconhecido nunca vira licença inventada),
  parse de slug/nome/deed CC, texto de confirmação para GUI/MCP,
  ponte para o gate da a08 e crédito `kdenlive:credit` (a16) recusado
  em `Deny`.
- **Upstream:** não altera o formato `.kdenlive`; é política de
  produto para o download automatizado, não parecer jurídico, e não
  bloqueia importar arquivo próprio manualmente.
- **MCP:** `media_search` devolve a avaliação por item e
  `media_download` (a10) só prossegue em `Allow` ou com confirmação
  vinculada ao texto exibido.

## Créditos automáticos de mídia stock/web (Fase 17, 30/12/2026)
- **Tipo:** outro (crédito/atribuição automática)
- **Por quê:** Fase 17 — quem baixa stock precisa creditar sem caçar
  autor/licença na mão depois; a atribuição antiga era uma frase HTML
  colada nas notas do projeto, sem estrutura nem dedupe.
- **Onde:** `src/onlineresources/credits.{hpp,cpp}` — property
  `kdenlive:credit` (JSON) carimbada no clip do bin ao baixar, com
  provider/id/título/autor/fonte/licença/força de atribuição
  (`required|appreciated|not_required|unknown`; `unknown` sempre
  aparece e avisa). Saídas regeneradas das properties: título final
  paginado sem URL, descrição TASL pronta para colar e `CREDITS.txt`
  completo (inclusive CC0) com escrita atômica.
- **Upstream:** property desconhecida é ignorada pelo Kdenlive normal;
  projeto abre sem degradação e as saídas são texto/título comuns.
- **MCP:** tool `credits` sugerida (a10): `list`, `description`,
  `write_file`, `end_title`; GUI (a11) com preview das 3 saídas.

## Google Imagens/Vídeos — decisão de NÃO integrar (Fase 17, 30/12/2026)
- **Tipo:** outro (decisão de produto/licença, sem código ativo)
- **Por quê:** a Custom Search JSON API, única rota oficial de busca de
  imagens do Google, fechou para novos clientes em 20/01/2026 e desliga
  em 01/01/2027; não existe busca oficial de vídeos/stock do Google e
  scraping viola os termos. Resultado de busca não concede licença.
- **Onde:** nenhum provider ativo; só exemplo não instalado fora do
  CMake (`data/resourceproviders/google_images.json.example`, fatia a05)
  para eventual legado BYOK com trava de sunset. Fontes da fase são os
  providers com licença clara (Pexels, Pixabay, Openverse, Shutterstock
  licenciado) e buscadores só como referência/manual (Bing/Yahoo).
- **Upstream:** nada muda no formato `.kdenlive`.
- **MCP:** nenhuma tool expõe busca no Google.

## Documentação de mídia online/stock (Fase 17, 30/12/2026)
- **Tipo:** outro (documentação)
- **Por quê:** Fase 17 tem regra de licença/chave/download espalhada por
  10+ fatias; usuário e integrador (GUI/MCP) precisam de uma referência
  única do que cada fonte permite e do contrato entre os núcleos.
- **Onde:** `dev-docs/online-media.md` — tabela de fontes, BYOK
  (variáveis/config), política allow/confirm/deny, download seguro,
  créditos e contrato GUI/MCP; testes de contrato em
  `tests/onlineresourcestest.cpp` (a14, sem rede/chave).
- **Upstream:** só documentação; formato `.kdenlive` intocado.
- **MCP:** documenta o contrato esperado de `media_search`/
  `media_download`/`credits` (a10), sem expor tool nova por si.
---

## Catálogo de modelos de IA (Fase 15, 29/12/2026)
- **Tipo:** outro (documentação — nenhum efeito/transição novo)
- **Por quê:** aceite da Fase 15 no PLAN.md pede catálogo documentado
  com tamanho, licença e hardware mínimo de cada modelo de IA
  (existentes: Whisper/Vosk, SeamlessM4T, SAM 2.1 automask, vidstab;
  novos: tradução, TTS/dublagem, matting, upscale, estabilização,
  detecção, VAD, separação/denoise, colorização, interpolação,
  geração, busca semântica), local primeiro e nuvem só opt-in.
- **Onde:** `dev-docs/mcp/ai-models.md` (novo). Nenhum código alterado.
- **Upstream:** sem impacto — é só documentação; nenhum arquivo
  `.kdenlive` muda. Quando os modelos forem implementados, o resultado
  deve pousar como clip/legenda/máscara comum (bake) para o projeto
  continuar abrindo no Kdenlive normal; registrar aqui qualquer
  exceção.
- **MCP:** documenta as tools existentes (`transcribe`,
  `media_analyze`, `subtitles`, `jobs`) e propõe nomes para as novas
  (`ai_models`, `tts`, `ai_effect`, `ai_generate`, `bin_search`) —
  propostas, implementação é dos outros agentes da fase.
- **Licenças (alerta do catálogo):** vários pesos populares são
  não-comerciais (SeamlessM4T, NLLB-200, XTTS-v2, F5-TTS, FLUX dev,
  pesos do Demucs, default `bria-rmbg` do rembg) e não podem ser
  default nem embutidos; detalhe e fontes no catálogo.

---

## Chroma key: não trocar por avfilter por performance (a27, 30/12/2026)
- **Tipo:** outro (documentação — nenhum efeito novo; nota em
  `data/effects/chroma.xml`)
- **Chroma key (a27):** NÃO trocar o `chroma` legado por
  `avfilter.chromakey`/`avfilter.hsvkey` por performance: medidos em
  1080p, os keyers do libavfilter custaram ~5–6× (chromakey) e ~4–5×
  (hsvkey) um passe de keying RGBA por frame (distância escalar por
  pixel), mesmo com slice threading. `avfilter.chromakey` segue
  excluído upstream; hsvkey é escolha de qualidade/semântica, não de
  custo.
- **Pendente da mesma frente:** `av.planes=7` no motion blur
  (`mcplive_motionblur.xml`) e `effect: null`/`planes: 7` no applet
  timelapse não estão nesta série (Fase 24 não integrada); reaplicar
  quando esses arquivos entrarem. Medição a27: planes=7 cortou
  ~1/3 a ~1/2 do custo/frame do tmix em fonte yuva 1080p,
  pixel-idêntico em clip opaco.
## Motion Blur temporal — `mcplive.motionblur` (Fase 24, 30/12/2026)
- **Tipo:** efeito
- **Por quê:** pedido do Pato: motion blur de verdade (obtudador), comportamento
  estudado observando os controles do CapCut (Blur/Blend/Direction/Speed),
  sem copiar código/assets proprietários.
- **Onde:** `data/effects/mcplive_motionblur.xml` sobre `avfilter.tmix`
  (média temporal de frames); parâmetros samples, weights
  (direção/blend), shutter angle e blend guardados no projeto.
- **Upstream:** NÃO abre no Kdenlive normal por desenho: projeto usando
  efeito MCPLive-only é salvo com document version 1.2 +
  `mcplive:requires`, e o upstream (que suporta até 1.1) rejeita com
  erro de versão. Nenhum PR upstream.
- **MCP:** aplicável via `effect_edit` pelo id `mcplive.motionblur`.
## ArtCraft integration (Phases 29-30)
Suite format registry, OTIO bridge manifest, shared templates, craft theme/launcher/home/icon (original assets).
