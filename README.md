# MuStart

Inicia aplicativos (servidores MU Online ou outros) e os reinicia se fecharem.
Versão em C++/Win32 do MU Server StartUp: um único `.exe`, sem .NET e sem instalação.

## Compilar

Requer o Visual Studio com "Desenvolvimento para desktop com C++".

    .\build.bat        (64 bits)
    .\build.bat x86    (32 bits)

O executável sai em `bin\MuStart.exe`.

## Dados

- Lista de aplicativos: `MuStart.xml`, na pasta do executável. Se não existir, lê o `StartUp.xml` do programa original.
- Opções: `HKCU\SOFTWARE\MuStart`. Se não existirem, usa as de `HKCU\SOFTWARE\StartUp`.

## Uso

- Adicionar: botão **+** ou arraste um `.exe` para a janela.
- Ordem de inicialização: arraste as linhas (ou `Ctrl` + setas). Os aplicativos sobem de cima para baixo.
- Duplo clique: Propriedades (parado) ou mostrar/ocultar a janela (rodando).
- Logs: menu **Logs**. São gravados em `MuStart.log` na pasta do executável; ao passar de 1 MB, o anterior vira `MuStart.log.old`.

## Releases

Cada envio para a `main` no GitHub compila o projeto e publica o `MuStart.exe` em **Releases** (`.github/workflows/release.yml`).
