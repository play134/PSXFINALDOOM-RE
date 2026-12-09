# PSXFINALDOOM-RE — Netplay

Fork do [PSXFINALDOOM-RE](https://github.com/Erick194/PSXFINALDOOM-RE) (engenharia reversa completa do Final Doom de PlayStation, por [GEC] / Erick194) com um **netcode tolerante a latência** para o modo link cable. Com ele, dois PS1 (ou dois emuladores) jogam Deathmatch e Cooperativo **pela internet**, não só pelo cabo.

É o mesmo netcode do fork do PSX Doom: **[play134/PSXDOOM-RE](https://github.com/play134/PSXDOOM-RE/tree/netplay)**. O protocolo, o driver e o netbridge são idênticos, então os dois jogos usam o mesmo bridge e o mesmo servidor de pareamento, cada um na sua fila.

> As mudanças ficam no branch [`netplay`](https://github.com/play134/PSXFINALDOOM-RE/tree/netplay). O `master` continua igual ao original.

## O que muda

O link cable original é um lockstep puro: a cada frame os dois consoles trocam 8 bytes e esperam a resposta. Qualquer atraso trava o jogo e um byte perdido dá "net error". Esta versão mantém o lockstep determinístico, mas:

- **Input delay automático**: o atraso (2 a 8 frames) é escolhido no handshake a partir do ping medido, escondendo até ~250 ms de RTT.
- **Redundância**: cada pacote repete os inputs ainda não confirmados, então a perda de um pacote é reparada pelo seguinte.
- **Driver SIO1 por IRQ** com buffer de 1 KB, no lugar da leitura bloqueante da `libcomb`.
- **Quadros com CRC** (`A5 5A tipo len payload crc16`), que ressincronizam sozinhos.
- **Épocas** em cada troca de tela (fase → intermission → fase): pacotes atrasados da tela anterior são descartados.
- **Correção de desync** em `Get_CfgCode`/`Get_CfgByCode`: o original decodificava errado os botões do outro jogador, e usar botões de ação dessincronizava a partida.

Detalhes do porte: **[NETCODE.md](NETCODE.md)**. O protocolo completo está no [NETCODE.md do PSX Doom](https://github.com/play134/PSXDOOM-RE/blob/netplay/NETCODE.md).

| Arquivo | Função |
| --- | --- |
| `PSXDOOM/psxnet.c`, `psxnet.h` | Núcleo do protocolo (C89, igual ao do PSX Doom) |
| `PSXDOOM/psxnet_sio.c` | Driver do SIO1 do PS1 (IRQ8), 117600 baud |
| `PSXDOOM/psxmain.c` | `Link_Conection` / `Update_Conection` / `Sync_*` reescritos e correção do `Get_CfgCode` |
| `PSXDOOM/d_main.c` | Barreira entre telas no `MiniLoop` |
| `PSXDOOM/doomdef.h` | `NET_TOLERANT` (1 = netcode novo, 0 = original) |
| `MAKEFILE.bat`, `MAIN.LNK` | Incluem `psxnet.obj` e `psxnet_sio.obj` |
| `tools/build_all.ps1` | Compila, gera o CD e recompila se as LBAs mudarem |

## Download

Baixe o patcher em **[Releases](https://github.com/play134/PSXFINALDOOM-RE/releases)** e arraste o `.cue` do seu CD (SLUS-00331) para cima do `PSXFINALDOOM-NET-patcher.exe`. Ele confere o CD, troca o executável pela versão netplay e remonta o CD numa pasta nova, sem alterar o original. O pacote não contém arquivos do jogo.

Para gerar um release: compile com `tools/build_all.ps1`, rode `python release/make_release.py vX.Y`, faça o commit de `release/` e envie a tag `vX.Y`. O GitHub monta o `.exe` e publica.

## Compilar

Você precisa do **seu próprio CD** do Final Doom (SLUS-00331). Nenhum arquivo do jogo é distribuído aqui.

1. Instale o Psy-Q SDK ([download](http://www.psxdev.net/downloads.html), [guia de instalação](http://www.psxdev.net/help/psyq_install.html)) em `C:\psyq` e copie o conteúdo da pasta `PSYQ` deste repositório para lá.
2. Extraia os arquivos do seu disco (bin/cue) para `PSXDOOM/GAME/CD` com o `extract_disc.py` do [fork do PSX Doom](https://github.com/play134/PSXDOOM-RE/blob/netplay/tools/extract_disc.py):
   ```powershell
   python extract_disc.py "C:\caminho\Final Doom (USA).cue" PSXDOOM/GAME/CD
   ```
3. Compile e gere a imagem do CD:
   ```powershell
   powershell -ExecutionPolicy Bypass -File tools/build_all.ps1
   ```
   O resultado é `PSXDOOM/GAME/PSXDOOM.cue` / `.bin`. O script repete a compilação se a tabela de LBAs (`PSXCDABS.C/.H`) mudar.

Para voltar ao netcode original, compile com `NET_TOLERANT` igual a `0` em `PSXDOOM/doomdef.h`.

## Jogar

Cada console fala serial com um PC rodando o **netbridge**, que transforma a serial do link cable em UDP/TCP:

```
PS1 A ──serial── netbridge A ══ internet ══ netbridge B ──serial── PS1 B
```

O jeito mais simples é pelo servidor de pareamento: nenhum jogador abre porta, e o servidor junta dois consoles do mesmo jogo automaticamente. O bridge reconhece sozinho que o disco é o Final Doom e entra na fila certa.

```powershell
pip install pyserial
python netbridge.py --serial COM3 --baud 117647 --server SERVIDOR:51134
```

- **Console real**: adaptador USB-serial de **3,3 V**. PS1 TX→RX, RX→TX, GND.
- **Emulador** ([PCSX-Redux](https://github.com/grumpycoders/pcsx-redux)): ative o SIO1 como servidor TCP em modo Raw e troque `--serial COM3 --baud 117647` por `--tcp-connect 127.0.0.1:PORTA`.
- Ligação direta sem servidor: um lado usa `--peer IP:PORTA`, o outro só `--udp-bind 0.0.0.0:PORTA`.

Depois, nos dois consoles, entre no menu de link normalmente e escolha o modo.

O netbridge e o servidor de pareamento (`matchserver.py`) ficam num repositório próprio.

## Estado

- Testado no **PCSX-Redux** com duas instâncias via netbridge, 30 ms ±20 ms de atraso e 5% de perda simulados: cerca de 2.000 frames em Cooperativo, sem erros, sem desync e sem CRC inválido.

## Créditos

- **[GEC] / Erick194**: engenharia reversa completa do PSX Final Doom ([PSXFINALDOOM-RE](https://github.com/Erick194/PSXFINALDOOM-RE)). Veja também [CONTRIBUTORS.md](CONTRIBUTORS.md).
- **lameguy64**: [mkpsxiso](https://github.com/Lameguy64/mkpsxiso) (a versão incluída foi modificada por Erick194 para gerar `PSXCDABS.C/.H`).
- **play134**: netcode tolerante a latência, netbridge e servidor de pareamento. YouTube: [@play134](https://www.youtube.com/@play134).

Final Doom e Doom são marcas da id Software. Este projeto não contém nem distribui arquivos do jogo.
