# Fila de render com prioridade via MCP (Fase 13, a04)

A GUI enfileira jobs (`WAITINGJOB` → running) em vez de lançar todos os
`kdenlive_render` de uma vez; o MCP lançava tudo em paralelo sem limite.
Agora:

- `render start priority=-100..100` (default 0): maior roda antes, FIFO
  dentro da mesma prioridade. Fora da faixa/não-inteiro: erro que ensina.
- Concorrência: 1 por padrão, `MCPLIVE_MCP_RENDER_MAX_CONCURRENT=1..8`
  para farm. `running`+`validating` ocupam slot.
- Snapshot continua sendo tirado no `start`: job na fila renderiza a
  timeline como submetida, mesmo editando enquanto espera.
- `status`/`list`: `priority`, `queue_position` (1 = próximo; 0 fora da
  fila), `queued_at`, `started_at` só quando começa de verdade. `list`
  vem ordenada (rodando, fila por prioridade, terminados) com resumo
  `max_concurrent/running/queued`.
- `dry_run`: `would_queue` + `queue_position_estimate`.
- Slot libera em conclusão/falha/cancel (inclusive cancel de job ainda
  na fila, que nunca lança processo) e o próximo da fila sobe sozinho.
  Falha síncrona ao lançar não trava a fila: tenta o próximo.
