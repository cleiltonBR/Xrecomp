# XRecomp — problemas restantes

Lista definida por Cleilton em 2026-12-16, depois de confirmar no aparelho
que os glitches gráficos sumiram na v31 (Vulkan (HakuX) + Turnip).
Trabalhamos um de cada vez, nesta ordem; um item só sai da lista quando
o teste dele no aparelho provar a correção.

## Pendentes

- [ ] **1. Desempenho — quedas grandes de FPS durante a gameplay.**
  Em andamento na v33 (não resolvido). Teste da v32 (2026-12-17, prints +
  log xrecomp-diag_2_9nzi.zip): FPS ainda caindo (22 fps/45,1 ms média
  25 mín 21; 29 fps média 14 mín 0; heartbeat 26–28 fps, busy 35,9
  ms/frame, p99 46 ms), sem regressão de glitch (stale=0). Async/cache
  confirmados ligados e compile síncrono zerado em gameplay, mas o
  parse do header do título lia a view contígua em vez da RAM guest
  (prebuild/record mortos, prebuilt=0 nas duas sessões) e o executor
  passava 15,8 ms/flip bloqueado em drains (11,7 de semáforo/report).
  v33: ponteiro do header corrigido + fallback title_id, semáforo/
  report assíncronos no decoder (RECOMP_HAKUX_ASYNC_SEM=0 desfaz),
  dirty() com cache de epoch. Evidência anterior: gameplay entre
  25 e 27 fps no log da v30 e relato de quedas grandes no teste da v31.
  Observação de Cleilton em 2026-12-16: as quedas acontecem às vezes ao
  disparar a arma. Auditoria da v32 achou a compilação assíncrona de
  shaders desligada no caminho HakuX apesar da opção ligada (log v30:
  shell effective=on, renderizador "asynchronous off, prebuild off";
  61 pipelines síncronas, 1.245 ms no total, máx. 41,5 ms). Critério de saída: mesma cena, FPS
  estável sem quedas grandes no overlay e no log, sem regressão dos
  glitches corrigidos (quadro atrasado, polígono gigante, quadro
  incompleto).
- [ ] **2. Estalo no áudio (crackling).**
  O anti-estalo entrou na v17 e o log da v30 não mostrou underruns na
  janela analisada, mas Cleilton continua ouvindo o estalo. Critério de
  saída: teste de escuta dele sem estalo, com contadores de áudio do log
  coerentes.
- [ ] **3. Lossless Scaling (gerador de quadros) não funciona.**
  Descobrir por que a geração de quadros não entra em ação no caminho
  Vulkan (HakuX). Critério de saída: multiplicação de quadros visível no
  overlay/log com o LSFG ligado, sem quebrar imagem nem desempenho.
- [ ] **4. Save state salva, mas não carrega.**
  Relato de Cleilton em 2026-12-16: toda tentativa dizia que não era
  permitido naquele ponto do jogo, tanto para salvar quanto para
  carregar. Na v32 passou a salvar; o load manual recusou 4 vezes
  (log 2026-12-17): thread guest 1006 esperando em NtWaitForSingleObjectEx
  (kernel call 234) num evento que só outra thread guest sinaliza —
  congelado, nunca retorna, e o settle do load exigia o retorno.
  Correção na v33, sem declarar resolvido: waits do guest em fatias
  de 50 ms e o load acorda a thread até o fim da chamada (só depois
  de prechecks + captura de backup; registros restaurados do estado,
  ou do backup se uma seção falhar). Recusa distinta no auto-resume
  (frame 11 via tail jump, não resumível em outra execução): v33
  recaptura até 4 vezes com o guest rodando; validação intacta.
  Critério de saída: salvar e recarregar um save state manual
  durante a gameplay, voltando ao mesmo ponto, provado no aparelho.
- [ ] **5. Overlay de FPS em placa militar como aprovado.**
  Cleilton relatou em 2026-12-16 que o contador aprovado (Opção 2 —
  Placa militar: placa escura oliva/preta, borda esquerda dourada, FPS
  grande, "FPS" dourado espaçado, ms à direita, linha Média/Mín/API)
  não está implementado como na prévia. Ajuste de Cleilton em
  2026-12-16: mesmo formato e cores da placa, mas TODO o texto amarelo
  na cor do "FPS" (número, ms e linha Média/Mín/API, sem texto branco);
  referência `xrecomp-placa-militar-arredondada.png`; cantos arredondados, estilo meio arredondado pedido por Cleilton em 2026-12-16 22:10. Na v32 a placa
  apareceu amarela e arredondada, mas com letras pixelizadas (fonte
  3x5 escalada) e cortada à direita ("HAKUX" virava "HAKI": palavras
  posicionadas por índice de byte, É/Í de 2 bytes empurravam a linha).
  v33: letras lisas com anti-aliasing (glifos Liberation Sans Bold
  rasterizados no tamanho final, plate_font.h), linha medida e
  desenhada com os mesmos advances, margem real do canto, escala por
  altura com filtro linear; prévia do código real em
  `xrecomp-placa-v33-previa.png`. Sem declarar resolvido. Critério de saída: placa visível nesse formato,
  texto todo amarelo, durante a gameplay no Vulkan (HakuX), provado no
  aparelho.

## Resolvidos (provados no aparelho)

- [x] Tela preta da missão nos jogos recompilados (v14, correção genérica).
- [x] Turnip não aplicado aos jogos Xbox / ausência de Vulkan (v17+).
- [x] Glitches gráficos no Vulkan (HakuX) + Turnip (v31, confirmado por
  Cleilton em 2026-12-16: "os glitches gráficos sumiram").

## Confirmação pendente (não é problema confirmado)

- FPS exato com o lock da v31 ainda não foi relatado; o item 1 mede isso.
