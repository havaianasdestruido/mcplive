# Render com proxy (Fase 13 a11)

`render start` aceita `proxy_render` (topo ou `export.proxy_render`;
divergência entre os dois ensina, tipo não-booleano ensina):

- `false` (padrão): renderiza os **originais**, mesmo com o modo proxy do
  projeto ligado — era o comportamento silencioso anterior, agora
  explícito e reportado.
- `true`: renderiza com os clipes proxy de baixa qualidade (preview
  rápido), igual ao checkbox da GUI, via
  `RenderRequest::setProxyRendering(true)`.

Validação que ensina (vale em `dry_run`):

- `true` com modo proxy do projeto desligado → erro `proxy_unavailable`
  (a GUI nem mostra o checkbox nesse estado; ligar via `media_proxy`).
- `true` sem nenhum clipe com proxy no bin → erro `proxy_unavailable`
  (senão renderizaria originais em silêncio).
- Proxy registrado mas arquivo sumido do disco → `warnings[]` no
  `dry_run`/`start` nomeando a contagem (pode sair preto/falhar).
- `true` sempre carrega o aviso de baixa qualidade, como a GUI.

`dry_run` reporta `proxy_render`, `project_proxy_enabled`,
`clips_with_proxy` e `warnings[]`; `start`/`status`/`list` reportam
`proxy_render` e `clips_with_proxy` do job. Gerar/destacar proxy continua
na tool `media_proxy` (status/enable/disable) — esta fatia é só a
escolha na hora de exportar.

Aceite pendente no binário: projeto com proxy gerado → `proxy_render=true`
mais rápido e visivelmente proxy; `false` volta aos originais. Golden 79
cobre dry_run/erros (projeto novo nasce com proxy desligado).
