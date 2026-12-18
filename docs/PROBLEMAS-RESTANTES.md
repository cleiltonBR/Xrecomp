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
  Em andamento na v34 (não resolvido). Cleilton relatou em 2026-12-18 que
  o áudio continua estalando e pediu as funcionalidades de áudio do
  HakuX implementadas no XRecomp, especialmente o áudio espacial/HRTF.
  Log da v33 (xrecomp-diag_0_ipu4.zip): underruns_total=0 na vida
  inteira, health de 31,2 s com q_min=1536, gap_max=15,9 ms, dry=0,
  dropped=1, fadeins=0 — e clip=487 saturações do clamp duro,
  concentradas no gameplay em rajadas (picos de tiros/explosões). Não é
  fome de buffer: é a mixagem roteada somando os bins (a mesma fonte em
  front+centro+back+send soma cópias e satura) e/ou descontinuidades
  não contadas, sobre a fila push do SDL. v34: saída AAudio transplantada
  do HakuX (callback + ring, LOW_LATENCY, reopen em troca de rota;
  RECOMP_AUDIO_OUT=sdl volta à v33), mixagem HakuX padrão (cada voz uma
  vez no maior ganho, multipass excluído do mix direto;
  RECOMP_APU_MIXDOWN=routed volta aos bins somados, único modo com o
  reverb I3DL2 nativo), opções PT-BR "Saída de áudio" e "Mixagem de
  áudio" global e por jogo, HRTF já ligado e no caminho (opção "Áudio
  3D" existente; vozes do MOH têm handle>=64, então o HRTF não atua
  neste título em nenhum dos dois apps — o espacial vem dos volumes por
  bin), instrumentação discriminante ([APU] health2: clip_mix/clip_sw
  por site, peak_pre, rms, jump_max/jumps, vozes/HRTF, util, cb/
  short_cb; bin_peak por bin; [AUD] out/mix/hrtf) e fim do flood de
  vozes (RECOMP_APU_TRACE não é mais forçado; RECOMP_APU_VOICE_TRACE
  traz as linhas por voz). O DSP GP/EP real do HakuX (~11 mil linhas,
  desligado por padrão lá) fica para uma etapa 2 atrás de opção própria
  desligada, com o ack atual como fallback. Critério de saída: teste de
  escuta dele sem estalo na mesma cena disparando, com clip~0,
  short_cb=0 e peak_pre coerentes no log.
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
  Log da v33 (2026-12-18): nova recusa, result=-21 "guest thread 1004
  is held at DISPATCH_LEVEL (in NV2A kick wait at 0x002DDF2A)", no slot
  1 e no auto-resume — o retry da v33 só cobria "already running"/
  "interpreter runs", então recusou na 1ª tentativa. Recusar naquele
  instante é correto (IRQL/gate não estão no estado). v34: DISPATCH
  entra no busy_retry (teto 1,5 s, sleep 50 ms, lift mantido na
  operação inteira), o auto-resume trata recusa transitória de captura
  como tentativa consumida com espera de 250 ms em vez de desistir, e
  o [STATE] ganha attempts=. Validação de restore intacta.
  Critério de saída: salvar e recarregar um save state manual
  durante a gameplay, voltando ao mesmo ponto, provado no aparelho.

## Resolvidos (provados no aparelho)

- [x] Tela preta da missão nos jogos recompilados (v14, correção genérica).
- [x] Turnip não aplicado aos jogos Xbox / ausência de Vulkan (v17+).
- [x] Glitches gráficos no Vulkan (HakuX) + Turnip (v31, confirmado por
  Cleilton em 2026-12-16: "os glitches gráficos sumiram").
- [x] Overlay de FPS em placa militar como aprovado (item 5; v33,
  confirmado por Cleilton no aparelho em 2026-12-18 00:31: letras lisas
  e placa inteira, como na prévia).

## Confirmação pendente (não é problema confirmado)

- FPS exato com o lock da v31 ainda não foi relatado; o item 1 mede isso.
