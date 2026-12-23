use anyhow::{Context, Result};
use clap::Parser;
use crossterm::{
    event::{self, KeyCode, KeyEvent},
    execute,
    terminal::{self, EnterAlternateScreen, LeaveAlternateScreen},
};
use ratatui::{
    Frame, Terminal,
    backend::CrosstermBackend,
    layout::{Alignment, Constraint, Direction, Layout},
    style::{Color, Modifier, Style},
    text::{Line, Span},
    widgets::{Block, Borders, List, ListItem, Paragraph},
};
use std::fs::File;
use std::io::{self, Read, Write};
use std::path::Path;
use std::process::Command;
use std::thread;
use std::time::Duration;

#[derive(Parser)]
#[command(name = "emuru-flasher")]
#[command(about = "Flash Emuru OS to a USB drive", long_about = None)]
struct Cli {
    /// Path to the Emuru ISO file
    #[arg(short, long, required = false)]
    iso: Option<String>,

    /// Path to the USB device (e.g., /dev/disk2)
    #[arg(short, long)]
    device: Option<String>,

    /// List available USB drives only
    #[arg(short, long)]
    list: bool,
}

#[derive(Clone)]
struct DriveInfo {
    name: String,
    device_name: Option<String>,
    volume_name: Option<String>,
    total_size: Option<String>,
    is_external: bool,
    partition_type: Option<String>,
}

fn list_usb_drives() -> Result<Vec<DriveInfo>> {
    let output = Command::new("diskutil")
        .args(["list"])
        .output()
        .context("Failed to run diskutil list")?;

    let output_str = String::from_utf8_lossy(&output.stdout);
    let mut drives = Vec::new();

    for line in output_str.lines() {
        if line.starts_with("/dev/disk") {
            let disk_name = line.split_whitespace().next().unwrap_or("");

            // Skip system drives (disk0, disk1, disk2 are typically internal)
            if disk_name == "/dev/disk0" || disk_name == "/dev/disk1" || disk_name == "/dev/disk2" {
                continue;
            }

            // Get drive info to check if it's internal or external
            let info = get_drive_info(disk_name)?;

            // Only show external drives
            if !info.is_external {
                continue;
            }

            // Skip if it's the boot volume
            if let Some(vol) = &info.volume_name {
                if vol == "Macintosh HD" || vol == "Macintosh HD - Data" || vol == "System" {
                    continue;
                }
            }

            drives.push(info);
        }
    }

    Ok(drives)
}

fn get_drive_info(device: &str) -> Result<DriveInfo> {
    let output = Command::new("diskutil")
        .args(["info", device])
        .output()
        .context(format!("Failed to get info for {}", device))?;

    let output_str = String::from_utf8_lossy(&output.stdout);
    let mut device_name = None;
    let mut volume_name = None;
    let mut total_size = None;
    let mut is_external = false;
    let mut partition_type = None;

    for line in output_str.lines() {
        if line.contains("Device Name") {
            device_name = line.split(':').nth(1).map(|s| s.trim().to_string());
        }
        if line.contains("Volume Name") {
            volume_name = line.split(':').nth(1).map(|s| s.trim().to_string());
        }
        if line.contains("Total Size") {
            total_size = line.split(':').nth(1).map(|s| s.trim().to_string());
        }
        if line.contains("External") {
            is_external = true;
        }
        if line.contains("Partition Type") {
            partition_type = line.split(':').nth(1).map(|s| s.trim().to_string());
        }
    }

    Ok(DriveInfo {
        name: device.to_string(),
        device_name,
        volume_name,
        total_size,
        is_external,
        partition_type,
    })
}

fn unmount_device(device: &str) -> Result<()> {
    // Try regular unmount first
    let status = Command::new("diskutil")
        .args(["unmountDisk", device])
        .status();

    if !status.map(|s| s.success()).unwrap_or(false) {
        // Force unmount if regular unmount fails
        let force_status = Command::new("diskutil")
            .args(["unmountDisk", "force", device])
            .status()
            .context(format!("Failed to force unmount {}", device))?;

        if !force_status.success() {
            anyhow::bail!("Failed to unmount {}", device);
        }
    }

    Ok(())
}

fn format_device(device: &str) -> Result<()> {
    let status = Command::new("diskutil")
        .args(["eraseDisk", "JHFS+", "Emuru", device])
        .status()
        .context(format!("Failed to format {}", device))?;

    if !status.success() {
        anyhow::bail!("Failed to format {}", device);
    }

    Ok(())
}

fn flash_iso(iso_path: &str, device: &str) -> Result<()> {
    let iso_path = Path::new(iso_path);
    if !iso_path.exists() {
        anyhow::bail!("ISO file not found: {}", iso_path.display());
    }

    let mut iso_file =
        File::open(iso_path).context(format!("Failed to open ISO file: {}", iso_path.display()))?;

    let mut iso_data = Vec::new();
    iso_file
        .read_to_end(&mut iso_data)
        .context("Failed to read ISO file")?;

    // Unmount the device first
    unmount_device(device)?;

    // Use dd with sudo to write the ISO to the device
    let status = Command::new("sudo")
        .args([
            "dd",
            &format!("if={}", iso_path.display()),
            &format!("of={}", device),
            "bs=1m",
            "status=progress",
        ])
        .status()
        .context("Failed to execute dd command")?;

    if !status.success() {
        anyhow::bail!("dd command failed");
    }

    Ok(())
}

fn ui(f: &mut Frame, drives: &[DriveInfo], selected: usize) {
    let chunks = Layout::default()
        .direction(Direction::Vertical)
        .margin(2)
        .constraints([
            Constraint::Length(3),
            Constraint::Length(1),
            Constraint::Min(0),
            Constraint::Length(1),
        ])
        .split(f.size());

    // Header
    let header = Paragraph::new(vec![Line::from(Span::styled(
        "Emuru OS Flasher v1.0",
        Style::default().add_modifier(Modifier::BOLD),
    ))])
    .alignment(Alignment::Center)
    .block(
        Block::default()
            .borders(Borders::ALL)
            .border_style(Style::default().fg(Color::Cyan)),
    );
    f.render_widget(header, chunks[0]);

    // Title
    let title = Paragraph::new("Select a USB drive to flash:").alignment(Alignment::Center);
    f.render_widget(title, chunks[1]);

    // Drive list
    let items: Vec<ListItem> = drives
        .iter()
        .enumerate()
        .map(|(i, drive)| {
            let style = if i == selected {
                Style::default()
                    .fg(Color::Green)
                    .add_modifier(Modifier::BOLD)
            } else {
                Style::default()
            };

            let mut lines = vec![
                Line::from(Span::styled(
                    format!("{} [{}]", if i == selected { ">" } else { " " }, i + 1),
                    style,
                )),
                Line::from(Span::styled(
                    format!("  Device: {}", drive.name),
                    Style::default().fg(Color::Gray),
                )),
            ];

            if let Some(name) = &drive.device_name {
                lines.push(Line::from(Span::styled(
                    format!("  Name: {}", name),
                    Style::default().fg(Color::Gray),
                )));
            }
            if let Some(vol) = &drive.volume_name {
                lines.push(Line::from(Span::styled(
                    format!("  Volume: {}", vol),
                    Style::default().fg(Color::Gray),
                )));
            }
            if let Some(size) = &drive.total_size {
                lines.push(Line::from(Span::styled(
                    format!("  Size: {}", size),
                    Style::default().fg(Color::Gray),
                )));
            }
            if drive.is_external {
                lines.push(Line::from(Span::styled(
                    "  Type: External",
                    Style::default().fg(Color::Cyan),
                )));
            }
            if let Some(ptype) = &drive.partition_type {
                lines.push(Line::from(Span::styled(
                    format!("  Partition: {}", ptype),
                    Style::default().fg(Color::Gray),
                )));
            }

            ListItem::new(lines)
        })
        .collect();

    let list = List::new(items)
        .block(Block::default().borders(Borders::ALL))
        .highlight_style(Style::default().add_modifier(Modifier::REVERSED));
    f.render_widget(list, chunks[2]);

    // Footer
    let footer = Paragraph::new("↑/↓: Navigate | Enter: Select | Esc: Quit")
        .alignment(Alignment::Center)
        .style(Style::default().fg(Color::Cyan));
    f.render_widget(footer, chunks[3]);
}

fn select_drive_interactive(drives: &[DriveInfo]) -> Result<Option<usize>> {
    terminal::enable_raw_mode()?;
    let mut stdout = io::stdout();
    execute!(stdout, EnterAlternateScreen)?;
    let backend = CrosstermBackend::new(stdout);
    let mut terminal = Terminal::new(backend)?;

    let mut selected = 0;

    loop {
        terminal.draw(|f| ui(f, drives, selected))?;

        if event::poll(Duration::from_millis(100))? {
            if let event::Event::Key(KeyEvent { code, .. }) = event::read()? {
                match code {
                    KeyCode::Up => {
                        if selected > 0 {
                            selected -= 1;
                        }
                    }
                    KeyCode::Down => {
                        if selected < drives.len() - 1 {
                            selected += 1;
                        }
                    }
                    KeyCode::Enter => {
                        execute!(terminal.backend_mut(), LeaveAlternateScreen)?;
                        terminal::disable_raw_mode()?;
                        return Ok(Some(selected));
                    }
                    KeyCode::Esc => {
                        execute!(terminal.backend_mut(), LeaveAlternateScreen)?;
                        terminal::disable_raw_mode()?;
                        return Ok(None);
                    }
                    _ => {}
                }
            }
        }
    }
}

fn confirm_action(device: &str) -> Result<bool> {
    println!();
    println!("========================================");
    println!("              WARNING!");
    println!("========================================");
    println!();
    println!("You are about to:");
    println!("  • Format: {}", device);
    println!("  • Flash: Emuru OS");
    println!();
    println!("This will PERMANENTLY ERASE all data on this drive!");
    println!();
    print!("Are you sure you want to continue? (yes/no): ");
    io::stdout().flush()?;

    let mut input = String::new();
    io::stdin().read_line(&mut input)?;

    Ok(input.trim().to_lowercase() == "yes")
}

fn main() -> Result<()> {
    let cli = Cli::parse();

    if cli.list {
        println!("Available USB drives:");
        let drives = list_usb_drives()?;
        if drives.is_empty() {
            println!("No USB drives found.");
        } else {
            for drive in &drives {
                println!("  {}", drive.name);
                if let Some(name) = &drive.device_name {
                    println!("    Device: {}", name);
                }
                if let Some(vol) = &drive.volume_name {
                    println!("    Volume: {}", vol);
                }
                if let Some(size) = &drive.total_size {
                    println!("    Size: {}", size);
                }
            }
        }
        return Ok(());
    }

    let iso_path = cli
        .iso
        .ok_or_else(|| anyhow::anyhow!("--iso argument is required"))?;

    println!("Scanning for USB drives...");
    let drives = list_usb_drives()?;
    if drives.is_empty() {
        anyhow::bail!("No USB drives found. Please insert a USB drive.");
    }

    let selected_index = select_drive_interactive(&drives)?;
    let selected_drive = match selected_index {
        Some(idx) => &drives[idx],
        None => {
            println!("Operation cancelled.");
            return Ok(());
        }
    };

    if !confirm_action(&selected_drive.name)? {
        println!("Operation cancelled.");
        return Ok(());
    }

    println!("Unmounting drive...");
    unmount_device(&selected_drive.name)?;
    thread::sleep(Duration::from_millis(500));

    println!("Formatting drive...");
    format_device(&selected_drive.name)?;
    thread::sleep(Duration::from_millis(500));

    println!("Flashing Emuru OS...");
    flash_iso(&iso_path, &selected_drive.name)?;

    println!();
    println!(
        "✓ Successfully flashed Emuru OS to {}!",
        selected_drive.name
    );
    println!();
    println!("You can now remove the USB drive and boot from it on your HP laptop.");
    println!();

    Ok(())
}
