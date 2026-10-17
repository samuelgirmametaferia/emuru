# Emuru in three minutes

A demonstration you can rehearse. Every command below was run, in this order, on the current image. Each spoken line makes one claim that the screen proves at the same moment.

## Before you start (once)

- Boot with `./x.sh desktop`. Lupine (dark, tiling) is the default desktop.
- Do one full rehearsal on a fresh image. `ark setup` claims the machine for good, so on later runs skip that step and just `ark elevate`.
- Pick a demo password you can type without looking (8+ characters).

## 0:00 – The machine (20 s)

Press **Super**, type `tour`, press **Enter**. On the first page, press **Show the machine**.

> "Emuru is an operating system I wrote from scratch. The kernel is about 43,000 lines of Rust; the C library, shell, tools, apps and desktops are another 27,000. Nothing here comes from Linux."

## 0:20 – No root (40 s)

Press **Super+Enter** for a terminal.

```text
ark setup sam
```

Type the password twice.

> "Unix has one account that can do anything. Emuru has none. I just became this machine's owner, and even I don't get unlimited power."

```text
ark lock ~/Documents
rm ~/Documents/welcome.txt
```

> "I locked my own Documents folder. Now even I can't delete a file in it."

```text
sudo
rm ~/Documents/welcome.txt
```

> "To do it, I prove it's me. That opens a five-minute window, for this terminal only. Every refusal is written to an audit log."

```text
kill 1
```

> "And nothing, not even the owner, can stop the process that keeps the system running. The refusal tells you why."

## 1:00 – It checks itself (15 s)

```text
fsck
```

> "That just read every block on the disk, about seventeen thousand of them, and checked each against its checksum. In under two seconds."

## 1:15 – The GPU (40 s)

```text
desk wallpaper galaxy
app open galaxy
```

Press **Super+2** for an empty workspace, so the live wallpaper shows. Then **Super+1** to come back to Galaxy. Drag inside it to tilt the disc.

> "Emuru has its own graphics API, called Rayleigh. That's 75,000 stars, and the GPU computes every orbit. The processor sends one number per frame, the time. It's one draw call, and the same galaxy can be the wallpaper behind every desktop."

## 1:55 – Desktops are apps (35 s)

Click inside the terminal first, so it has the keyboard. Then run:

```text
rice harbor
```

> "The whole desktop is just a program. I swap it while everything keeps running."

Wait for Harbor (light, with a dock), then:

```text
rice windows
```

> "Three different desktops, one system underneath. Apps describe themselves once, their icon, colour and the permissions they need, and every desktop reads the same description."

## 2:30 – Close (30 s)

Open the Tour again (Start menu or `app open tour`), go to the last page, and press **Run the self-test**. It takes about a minute, so start it while you deliver the close.

> "Emuru tests itself. While I was building it, this test found four real bugs. One of them made the shell randomly lose a command's output. The test now passes all 57 checks.
>
> I wanted to know what an operating system would look like if nothing in it, not even its owner, had unlimited power. This is my answer, and it runs."

## If something goes wrong

- **Typing goes to the wrong window.** The new window took focus. Click the terminal.
- **`ark setup` says the machine already has an owner.** You rehearsed on this image. Use `sudo` with your rehearsal password.
- **No GPU (software rendering).** Galaxy and the live wallpaper need VirGL; skip the GPU segment. Everything else works without it.
