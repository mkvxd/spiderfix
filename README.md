<div align="center">

# SpiderFix

**Marvel's Spider-Man 2 em placas de vídeo DirectX 12 com feature level 12_0.**

![Versão](https://img.shields.io/badge/vers%C3%A3o-1.0-2ea44f)
![Windows](https://img.shields.io/badge/Windows-10%20%7C%2011%20x64-0078D4?logo=windows&logoColor=white)
![Testado](https://img.shields.io/badge/testado-RX%20580-ED1C24?logo=amd&logoColor=white)

[English](README_EN.md)

</div>

O jogo pede feature level 12_1 e não abre em placas que param no 12_0, como a Radeon RX 580. O SpiderFix é uma única `d3d12.dll` que você coloca na pasta do jogo. Ela corrige as chamadas que falham nessas placas e repassa todo o resto para o DirectX do Windows. Não tem instalador, configuração nem janela, e não altera nada fora da pasta do jogo.

Em placas que já suportam 12_1 a DLL percebe sozinha e não mexe em nada.

## Instalar

1. Feche o jogo.
2. Baixe a `d3d12.dll` da [última versão](https://github.com/mkvxd/spiderfix/releases/latest).
3. Copie para a pasta do jogo, ao lado do `Spider-Man2.exe`.
4. Abra o jogo.

Se já existir uma `d3d12.dll` de outro mod nessa pasta (OptiScaler, ReShade instalado como d3d12), guarde-a em outro lugar antes. As duas não funcionam juntas.

Para conferir o download (opcional):

```powershell
Get-FileHash .\d3d12.dll -Algorithm SHA256              # compare com o SHA256SUMS.txt da versão
gh attestation verify d3d12.dll --repo mkvxd/spiderfix  # exige GitHub CLI
```

Para desinstalar, apague a `d3d12.dll` da pasta do jogo e, se quiser, o `spiderfix.log`.

## Linux (Proton)

1. Copie a `d3d12.dll` para a pasta do jogo, ao lado do `Spider-Man2.exe`.
2. Na Steam, coloque nas opções de inicialização do jogo:

```
WINEDLLOVERRIDES="d3d12=n,b" %command%
```

Não defina `VKD3D_FEATURE_LEVEL=12_1`: a DLL passa a ver uma placa 12_1 nativa e se desliga sozinha.

Para confirmar que funcionou, procure no `spiderfix.log` a linha `Tentativa D3D12CreateDevice FL 12_0: HRESULT 0x00000000`.

## Requisitos

- Windows 10 ou 11, 64 bits.
- Placa com DirectX 12 feature level 12_0, como as Radeon RX 400 e RX 500. Só a RX 580 foi testada. Placas abaixo de 12_0 (Radeon HD 7000, R7 250, R9 270/280) não funcionam.
- Memória virtual suficiente: o jogo chega a reservar 15 a 17 GB. Com 16 GB de RAM e o arquivo de paginação automático, ele pode fechar sozinho no carregamento. Veja [Problemas comuns](#problemas-comuns).

## Opções

Duas variáveis de ambiente, ambas opcionais:

| Variável | Efeito |
|---|---|
| `SPIDERFIX_LOG=0` | Não grava o `spiderfix.log`. |
| `SPIDERFIX_FORCE=1` | Aplica as correções mesmo em placa 12_1 ou superior. Serve só para diagnóstico. |

## O log

A DLL grava `spiderfix.log` ao lado dela. Acima de 512 KB o arquivo vira `spiderfix.log.old` e um novo começa.

| Linha | O que significa |
|---|---|
| `D3D12CreateDevice liberado pelo proxy` | As correções estão ativas. |
| `GPU nativa 12_1+: bypass, fix ignorado` | A placa já suporta 12_1 e a DLL não interfere. |
| `Depth-only PSO retry without PS ... ROV=sim` | O driver recusou um shader e a DLL refez o pipeline sem ele. É o comportamento esperado na RX 580. |
| `Aviso GPU suprimido` | O aviso de placa incompatível do jogo foi dispensado. |

## Problemas comuns

| Sintoma | O que fazer |
|---|---|
| O jogo fecha no carregamento, sem mensagem | No caso testado era falta de memória virtual. Abra `sysdm.cpl` > Avançado > Desempenho > Configurações > Avançado > Memória virtual > Alterar. Desmarque o automático e defina em `C:` tamanho inicial 16384 MB e máximo 32768 MB. Reinicie o PC. |
| O jogo não abre depois de copiar a DLL | Procure outra `d3d12.dll` ou um proxy que também mexa no DirectX (`dxgi.dll`) na pasta do jogo. Carregadores de mod como `winmm.dll` convivem com o SpiderFix. |
| Algum efeito visual fica incompleto | É o custo da correção de shaders, explicado em [Como funciona](#como-funciona). Sem ela o jogo trava. |
| Trava na tela de carregamento | Último recurso: renomeie `cache.pso` para `cache.pso.disabled` na pasta do jogo e em `%APPDATA%\Insomniac Games\Marvel's Spider-Man 2`. O jogo recompila os shaders na próxima sessão, que carrega mais devagar. |
| O `spiderfix.log` não aparece | Confira se `SPIDERFIX_LOG=0` está definida e se a pasta do jogo aceita gravação. |

Se o problema continuar, abra uma [issue](https://github.com/mkvxd/spiderfix/issues) e anexe o `spiderfix.log`.

## Como funciona

| Parte | O que a DLL faz |
|---|---|
| Detecção | Pergunta ao driver se a placa escolhida pelo jogo suporta 12_1. Se suportar, repassa tudo sem nenhuma correção. |
| Criação do device | Cria o device em 12_0 quando o jogo pede 12_1. Placas abaixo de 12_0 recebem o erro do driver em vez de um device que travaria depois. |
| Consulta de recursos | Quando o jogo pergunta se a placa suporta 12_1 (sem aceitar 12_0 na mesma pergunta), responde 12_0, e só se a placa chega mesmo a 12_0. Nenhum outro recurso é falsificado. |
| Shaders recusados | A RX 580 recusa pipelines de profundidade cujo pixel shader usa ROV (rasterizer ordered views). Devolver esse erro trava o jogo com `0x887A0006`. A DLL refaz o pipeline sem o pixel shader e lembra o shader, para não repetir a chamada recusada. Nos testes, todos os 85 shaders recusados usavam ROV. O custo é perder o que esse passe escreveria, o que pode deixar algum efeito incompleto. |
| Aviso do jogo | Dispensa o popup de placa incompatível nos 3 primeiros minutos. Nunca esconde avisos de crash, de device removido ou de falta de memória. |
| Overlays | Se um overlay copia a tabela de funções do device, a DLL reconhece a tabela pela maioria das funções e continua funcionando. |
| Resto do DirectX | Todas as outras funções vão direto para a DLL do Windows. |

## Compilar

Instale o Visual Studio 2022 ou mais novo, ou o Build Tools, com **Desenvolvimento para desktop com C++** (MSVC x64 e Windows 11 SDK). Num PowerShell x64:

```powershell
.\scripts\build_spider_proxy.ps1   # gera release\d3d12.dll
.\tests\proxy_test.ps1             # testes unitários com driver falso, sem GPU
.\tests\smoke_test.ps1             # carrega a DLL e cria um device de verdade
.\tests\stubs_test.ps1             # repasse das funções e opção de log
```

O build é reprodutível (`/Brepro`), trata avisos como erro e usa CRT estático: não depende de nenhum redistributable.

## Testado em

| Jogo | Loja | Placa | Driver | Resultado |
|---|---|---|---|---|
| 2.810.0.0 | Steam | RX 580 2048SP | 26.12.1 | Funciona |
| não registrada | Steam | RX 580 2048SP | Linux, Mesa 26.3.3 (RADV), proton-cachyos-slr 11.0.20261204 | Funciona |

Testou em outra placa? Abra uma issue com o resultado.

## Segurança

A DLL não é assinada e altera a tabela de importação do jogo para dispensar o aviso, por isso alguns antivírus acusam falso positivo. Confira o hash e o atestado do download antes de criar uma exclusão, e crie a exclusão só para a pasta do jogo. A DLL não acessa a rede e só grava o próprio log.

## Licença

MIT, veja [LICENSE](LICENSE). Projeto não oficial, sem vínculo com Insomniac, Nixxes, Sony ou AMD.
