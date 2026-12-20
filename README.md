# HyperFS — pacchetto di passaggio (20 dicembre 2026)

Contiene tutto il lavoro della sessione su claude.ai, per continuare dal server di
prova con Claude desktop.

```
CLAUDE.md                          istruzioni di progetto per la prossima sessione
docs/00-stato-progetto-originale.md   nota di progetto 0.1 (documento di partenza)
docs/01-decisioni-architettura.md     principi e decisioni emersi nella discussione
docs/02-misure-2026-12-20.md          analisi delle misure su /dati e C:\Windows
docs/03-piano-v0.1.md                 scelte, formato su disco (bozza), fasi, rischi
docs/misure/*.txt                     rapporti originali di misura_fs 1.0
tools/misura_fs.py                    script di misura, versione 1.1
tools/test/genera_prova.py            albero di prova con risultati noti
```

## Come usarlo

1. Copia l'archivio sul server di prova e scompattalo, per esempio:
   `scp hyperfs-handoff-2026-12-20.zip utente@server-di-prova:~ && ssh utente@server-di-prova 'unzip hyperfs-handoff-2026-12-20.zip'`
2. Facoltativo ma consigliato: `cd hyperfs && git init && git add . && git commit -m "Passaggio da claude.ai"`.
3. Apri la cartella `hyperfs` nella sessione SSH di Claude desktop. Se la sessione usa
   Claude Code, `CLAUDE.md` nella cartella del progetto viene caricato come istruzioni.
4. Primo messaggio suggerito: «Leggi CLAUDE.md e docs/03-piano-v0.1.md e inizia dalla
   fase F0 sul server».
