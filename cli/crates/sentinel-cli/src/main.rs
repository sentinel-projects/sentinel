use clap::{CommandFactory, Parser, Subcommand, ValueEnum};
use sentinel_ipc::{Client, Error, default_socket_path};
use serde_json::{Value, json};
use std::sync::atomic::{AtomicBool, Ordering};
use std::{
    io::{self, IsTerminal, Read, Write},
    path::PathBuf,
    sync::{Arc, Mutex},
};

#[derive(Clone, Copy, Debug, Default, ValueEnum, PartialEq)]
enum Output {
    #[default]
    Text,
    Json,
    StreamJson,
}
#[derive(Parser)]
#[command(name="sentinel", version=sentinel_ipc::APP_VERSION, about="Sentinel terminal client for the authoritative local daemon", after_help="Examples:\n  sentinel status --output json\n  echo 'inspect this repository' | sentinel run --output stream-json\n  sentinel model select ollama <installed-model>\n  sentinel tui\n\nStart sentinel-daemon externally before runtime commands. No daemon or provider fallback is launched.")]
struct Cli {
    /// Output format; machine formats contain no human prose on stdout
    #[arg(long, global = true, value_enum, default_value = "text")]
    output: Output,
    /// Local daemon socket endpoint
    #[arg(long, global=true, default_value_os_t=default_socket_path())]
    socket: PathBuf,
    #[command(subcommand)]
    command: Option<Commands>,
}
#[derive(Subcommand)]
enum Commands {
    /// Connection, daemon version, uptime and runtime status
    Status,
    /// Discover models through the daemon's ModelService
    Models,
    /// Inspect or explicitly select the model for future requests
    Model {
        #[command(subcommand)]
        command: ModelCommand,
    },
    /// List resumable daemon-owned conversations
    Sessions,
    /// Create, inspect or manage one daemon-owned conversation
    Session {
        #[command(subcommand)]
        command: SessionCommand,
    },
    /// Cancel an active run by its identifier
    Cancel { run_id: String },
    /// Read or change daemon settings exposed to the terminal
    Config {
        #[command(subcommand)]
        command: Option<ConfigCommand>,
    },
    /// Show recorded Agent activity for a session
    AgentHistory {
        session_id: String,
        /// Limit to one run
        #[arg(long)]
        run: Option<String>,
    },
    /// List, select or attach a root through daemon-owned workspace authority
    Workspace {
        #[command(subcommand)]
        command: WorkspaceCommand,
    },
    /// Review observed workspace changes since an Agent run began
    Changes { session_id: String },
    /// Take back the file changes of a session's latest Agent run
    Undo { session_id: String },
    /// Provider readiness and discovery controls
    Provider {
        #[command(subcommand)]
        command: ProviderCommand,
    },
    /// Send a Chat message (no Agent execution)
    Chat(Task),
    /// Execute a task through AgentRuntime
    Agent(Task),
    /// Execute an Agent task; alias for agent
    Run(Task),
    /// Attach the TUI to an existing session
    Attach { session_id: String },
    /// Open the interactive terminal interface
    Tui {
        #[arg(long)]
        session: Option<String>,
    },
    /// Inspect installation, providers, workspace, tools and service readiness
    Doctor,
    /// Print shell completions; redirect to a file and install manually
    Completions {
        #[arg(value_enum)]
        shell: clap_complete::Shell,
    },
    /// Request authoritative daemon shutdown
    Shutdown,
}
#[derive(clap::Args)]
struct Task {
    /// Task text. Explicit arguments take precedence over piped stdin
    #[arg(num_args = 0..)]
    text: Vec<String>,
    /// Resume an existing session instead of creating one
    #[arg(long)]
    session: Option<String>,
}
#[derive(Subcommand)]
enum SessionCommand {
    /// Create an empty conversation
    Create { title: String },
    /// Show a conversation's state and latest output
    Show { session_id: String },
    /// Print a conversation's messages
    History { session_id: String },
    /// Rename a conversation
    Rename { session_id: String, title: String },
    /// Archive a conversation (--undo to restore)
    Archive {
        session_id: String,
        #[arg(long)]
        undo: bool,
    },
    /// Pin a conversation (--undo to unpin)
    Pin {
        session_id: String,
        #[arg(long)]
        undo: bool,
    },
    /// Permanently delete a conversation; repeat its identifier with --confirm
    Delete {
        session_id: String,
        #[arg(long, value_name = "SESSION_ID")]
        confirm: String,
    },
}
#[derive(Subcommand)]
enum ConfigCommand {
    /// Print one exposed setting, or all of them
    Get { key: Option<SettingKey> },
    /// Change one exposed setting
    Set { key: SettingKey, value: String },
}
#[derive(Clone, Copy, ValueEnum)]
enum SettingKey {
    #[value(name = "ollamaEndpoint")]
    OllamaEndpoint,
    #[value(name = "routingMode")]
    RoutingMode,
    #[value(name = "appLanguage")]
    AppLanguage,
    #[value(name = "themeName")]
    ThemeName,
}
impl SettingKey {
    const EXPOSED: [Self; 4] = [
        Self::OllamaEndpoint,
        Self::RoutingMode,
        Self::AppLanguage,
        Self::ThemeName,
    ];
    fn name(self) -> &'static str {
        match self {
            Self::OllamaEndpoint => "ollamaEndpoint",
            Self::RoutingMode => "routingMode",
            Self::AppLanguage => "appLanguage",
            Self::ThemeName => "themeName",
        }
    }
}
fn validate_title(title: &str) -> Result<(), Error> {
    if title.trim().is_empty() || title.len() > 256 || title.chars().any(char::is_control) {
        return Err(Error::Usage(
            "Title must contain 1..256 UTF-8 bytes without control characters.".into(),
        ));
    }
    Ok(())
}
fn conversation_action(action: &str, session_id: &str, arguments: Value) -> (&'static str, Value) {
    // The daemon resolves conversation actions against payload.session_id (it switches to that
    // conversation first), so the target must be sent there as well as in the arguments.
    (
        "desktop.action",
        json!({"action":action,"arguments":arguments,"session_id":session_id}),
    )
}
/// A model pull may transfer many gigabytes, so it needs explicit consent: `--yes`, or an
/// answer on an interactive terminal. Non-interactive use without `--yes` is a usage error.
fn confirm_pull(model: &str, yes: bool) -> Result<(), Error> {
    if yes {
        return Ok(());
    }
    // Both ends must be a terminal: a prompt written to a redirected stderr is invisible and
    // the command would wait for an answer nobody was asked for.
    if !io::stdin().is_terminal() || !io::stderr().is_terminal() {
        return Err(Error::Usage(
            "model pull downloads without a terminal prompt only with --yes.".into(),
        ));
    }
    eprint!("Download Ollama model '{model}'? This may transfer several GB. [y/N] ");
    let _ = io::stderr().flush();
    let mut answer = String::new();
    io::stdin()
        .read_line(&mut answer)
        .map_err(|e| Error::Usage(e.to_string()))?;
    if pull_answer_accepts(&answer) {
        Ok(())
    } else {
        Err(Error::Cancelled)
    }
}
fn pull_answer_accepts(answer: &str) -> bool {
    matches!(answer.trim().to_ascii_lowercase().as_str(), "y" | "yes")
}
#[derive(Subcommand)]
enum ModelCommand {
    /// List discovered models; same as `sentinel models`
    List,
    /// Download an Ollama model through the daemon (may be several GB); asks first on a
    /// terminal, otherwise requires --yes
    Pull {
        model: String,
        /// Download without asking for confirmation
        #[arg(long)]
        yes: bool,
    },
    /// Show the Ollama download state
    PullStatus,
    /// Inspect current selection
    Current,
    /// Select an installed/discovered model; unavailable selections are rejected
    Select { provider: String, model: String },
}
#[derive(Subcommand)]
enum WorkspaceCommand {
    List,
    Create {
        name: String,
        #[arg(long, default_value = "Coding")]
        template: String,
    },
    Select {
        workspace_id: String,
    },
    /// Attach an existing folder; this selects no permissions or model implicitly
    Root {
        workspace_id: String,
        path: PathBuf,
    },
}
#[derive(Subcommand)]
enum ProviderCommand {
    List,
    Refresh,
    Select {
        provider: String,
    },
    /// Set a local provider endpoint through daemon settings
    Endpoint {
        #[arg(value_enum)]
        provider: LocalProvider,
        url: String,
    },
}
#[derive(Clone, Copy, ValueEnum)]
enum LocalProvider {
    Ollama,
    LmStudio,
    LlamaCppServer,
}
impl LocalProvider {
    fn setting(self) -> &'static str {
        match self {
            Self::Ollama => "ollamaEndpoint",
            Self::LmStudio => "lmStudioEndpoint",
            Self::LlamaCppServer => "llamaCppEndpoint",
        }
    }
}
fn main() {
    let cli = match Cli::try_parse() {
        Ok(cli) => cli,
        Err(error) => {
            if error.exit_code() != 0 {
                let args = std::env::args()
                    .skip(1)
                    .take_while(|arg| arg != "--")
                    .collect::<Vec<_>>();
                if args
                    .iter()
                    .any(|arg| arg == "--output=json" || arg == "--output=stream-json")
                    || args.windows(2).any(|args| {
                        args[0] == "--output" && ["json", "stream-json"].contains(&args[1].as_str())
                    })
                {
                    println!(
                        "{}",
                        json!({"schema_version":1,"type":"error","error":{"code":"cli-usage","message":error.to_string()},"exit_code":2})
                    );
                }
            }
            let _ = error.print();
            std::process::exit(error.exit_code());
        }
    };
    let output = cli.output;
    if let Err(error) = run(cli) {
        if output != Output::Text {
            println!(
                "{}",
                json!({"schema_version":1,"type":"error","error":{"code":error.code(),"message":error.to_string()},"exit_code":error.exit_code()})
            );
        }
        eprintln!("sentinel: {error}");
        std::process::exit(error.exit_code());
    }
}
fn emit(value: Value, output: Output, name: &str) {
    match output {
        Output::Json => println!("{value}"),
        Output::StreamJson => println!(
            "{}",
            json!({"schema_version":1,"type":"result","name":name,"payload":value})
        ),
        Output::Text => match name {
            "daemon.status" => println!(
                "Connected to Sentinel {}\nIPC {}.{} · uptime {} ms · {} active runs · {} sessions\nEndpoint: {}",
                value["daemon_version"].as_str().unwrap_or("unknown"),
                value["protocol_major"],
                value["protocol_minor"],
                value["uptime_ms"],
                value["active_runs"],
                value["sessions"],
                value["endpoint"].as_str().unwrap_or("unknown")
            ),
            "model.list" => {
                if value["models"].as_array().is_none_or(Vec::is_empty) {
                    println!(
                        "No models discovered. Run sentinel doctor and configure/start an existing provider; no fallback is selected."
                    );
                }
                for row in value["models"].as_array().into_iter().flatten() {
                    println!(
                        "{} / {}",
                        row["provider_id"].as_str().unwrap_or("?"),
                        row["model_id"].as_str().unwrap_or("?")
                    );
                }
            }
            "session.list" => {
                for row in value["sessions"].as_array().into_iter().flatten() {
                    println!(
                        "{}  {}  {} / {}  [{}]",
                        row["title"].as_str().unwrap_or("Untitled"),
                        row["session_id"].as_str().unwrap_or("?"),
                        row["provider_id"].as_str().unwrap_or("?"),
                        row["model_id"].as_str().unwrap_or("?"),
                        row["state"].as_str().unwrap_or("idle")
                    );
                }
            }
            "provider.list" => {
                let selected = value["properties"]["activeRuntimeProviderLabel"]
                    .as_str()
                    .unwrap_or("");
                for row in value["providers"].as_array().into_iter().flatten() {
                    let id = row["provider_id"].as_str().unwrap_or("?");
                    let models = row["models"].as_array().map_or(0, Vec::len);
                    println!(
                        "{} {:<18} {:<10} {:<11} {} model{}",
                        if id == selected { "*" } else { " " },
                        id,
                        row["health"].as_str().unwrap_or("?"),
                        row["catalog"].as_str().unwrap_or("?"),
                        models,
                        if models == 1 { "" } else { "s" }
                    );
                }
                if !selected.is_empty() {
                    println!(
                        "\nSelected: {} / {} ({})",
                        selected,
                        value["properties"]["activeRuntimeModelLabel"]
                            .as_str()
                            .unwrap_or("no model"),
                        value["properties"]["activeRuntimeReadinessState"]
                            .as_str()
                            .unwrap_or("unknown")
                    );
                }
            }
            "workspace.list" => {
                let current = value["workspace"]["id"].as_str().unwrap_or("");
                for row in value["workspaces"].as_array().into_iter().flatten() {
                    if row["archived"].as_bool() == Some(true) {
                        continue;
                    }
                    let id = row["id"].as_str().unwrap_or("?");
                    let root = row["root"].as_str().unwrap_or("");
                    println!(
                        "{} {:<24} {}  {}",
                        if id == current { "*" } else { " " },
                        row["name"].as_str().unwrap_or("?"),
                        id,
                        if root.is_empty() { "(no folder)" } else { root }
                    );
                }
            }
            "config.get" => {
                if let Some(settings) = value.as_object() {
                    for (key, setting) in settings {
                        println!(
                            "{key} = {}",
                            setting
                                .as_str()
                                .map_or_else(|| setting.to_string(), str::to_owned)
                        );
                    }
                }
            }
            "agent.undo" => println!("{}", value["summary"].as_str().unwrap_or("")),
            "doctor" => {
                let machine = &value["machine"];
                for program in machine["programs"].as_array().into_iter().flatten() {
                    println!(
                        "{:<14} {}",
                        program["name"].as_str().unwrap_or("?"),
                        program["path"].as_str().unwrap_or("NOT FOUND")
                    );
                }
                println!(
                    "sandbox        {} ({})",
                    machine["sandbox"]["backend"].as_str().unwrap_or("-"),
                    machine["sandbox"]["enforcement"].as_str().unwrap_or("-")
                );
                println!(
                    "provider       {} / {} · agent {}",
                    machine["provider"]["provider_id"].as_str().unwrap_or("-"),
                    machine["provider"]["model_id"].as_str().unwrap_or("-"),
                    machine["provider"]["agent_path"].as_str().unwrap_or("-")
                );
                let problems = machine["problems"].as_array().cloned().unwrap_or_default();
                if problems.is_empty() {
                    println!("No problems found.");
                }
                for problem in problems {
                    println!("PROBLEM: {}", problem.as_str().unwrap_or(""));
                }
                println!("\nFull report (send this when asking for help):");
                println!("{}", serde_json::to_string_pretty(&value).unwrap());
            }
            _ => println!("{}", serde_json::to_string_pretty(&value).unwrap()),
        },
    }
}
fn run(cli: Cli) -> Result<(), Error> {
    let output = cli.output;
    let socket = cli.socket;
    let command = cli.command.unwrap_or(Commands::Status);
    match &command {
        Commands::Completions { shell } => {
            clap_complete::generate(*shell, &mut Cli::command(), "sentinel", &mut io::stdout());
            return Ok(());
        }
        Commands::Attach { session_id } => {
            if output != Output::Text {
                return Err(Error::Usage("attach requires --output text".into()));
            }
            return sentinel_tui::run(&socket, Some(session_id));
        }
        Commands::Tui { session } => {
            if output != Output::Text {
                return Err(Error::Usage("tui requires --output text".into()));
            }
            return sentinel_tui::run(&socket, session.as_deref());
        }
        _ => {}
    }
    // Validate task input before connecting or creating a session.
    let task = match &command {
        Commands::Chat(task) | Commands::Agent(task) | Commands::Run(task) => Some(task),
        _ => None,
    };
    let mut text = task.map(|t| t.text.join(" ")).unwrap_or_default();
    if task.is_some() {
        if text.is_empty() && !io::stdin().is_terminal() {
            io::stdin()
                .take(65537)
                .read_to_string(&mut text)
                .map_err(|e| Error::Usage(e.to_string()))?;
        }
        if text.trim().is_empty() || text.len() > 65536 {
            return Err(Error::Usage("Task must contain 1..65536 UTF-8 bytes. Supply text or pipe stdin; positional text takes precedence.".into()));
        }
    }
    match &command {
        Commands::Session {
            command: SessionCommand::Create { title } | SessionCommand::Rename { title, .. },
        } => validate_title(title)?,
        Commands::Session {
            command:
                SessionCommand::Delete {
                    session_id,
                    confirm,
                },
        } if session_id.is_empty() || session_id != confirm => {
            return Err(Error::Usage(
                "Pass the exact session ID to --confirm.".into(),
            ));
        }
        Commands::Model {
            command: ModelCommand::Pull { model, .. },
        } if model.trim().is_empty()
            || model.len() > 256
            || model.chars().any(char::is_control) =>
        {
            return Err(Error::Usage(
                "Model ID must contain 1..256 UTF-8 bytes without control characters.".into(),
            ));
        }
        _ => {}
    }
    if let Commands::Model {
        command: ModelCommand::Pull { model, yes },
    } = &command
    {
        // Confirm before connecting: a declined or unconfirmed pull never reaches the daemon.
        confirm_pull(model, *yes)?;
    }
    let mut client = Client::connect(&socket, "sentinel-cli")?;
    client.set_read_timeout(Some(std::time::Duration::from_secs(10)))?;
    if let Commands::Session { command } = &command {
        // Conversation management goes through the daemon's Desktop action authority.
        let needs = if matches!(
            command,
            SessionCommand::Create { .. } | SessionCommand::Show { .. }
        ) {
            "sessions"
        } else if matches!(command, SessionCommand::History { .. }) {
            "session-messages"
        } else {
            "desktop-projection"
        };
        if !client.capabilities().iter().any(|c| c == needs) {
            return Err(Error::Remote("unsupported-capability".into()));
        }
    }
    if let Commands::AgentHistory { session_id, run } = &command {
        // session_id scopes the runs (and any --run detail) to this conversation.
        let history = client.request(
            "agent.history",
            json!({"run_id":run.as_deref().unwrap_or_default(),"before_time":"","before_id":"","session_id":session_id}),
        )?;
        emit(history, output, "agent.history");
        return Ok(());
    }
    if let Commands::Config {
        command: None | Some(ConfigCommand::Get { .. }),
    } = &command
    {
        let key = match &command {
            Commands::Config {
                command: Some(ConfigCommand::Get { key }),
            } => *key,
            _ => None,
        };
        let reply = client.request("desktop.settings", json!({}))?;
        let values = &reply["values"];
        let selected: serde_json::Map<String, Value> = SettingKey::EXPOSED
            .into_iter()
            .filter(|k| key.is_none_or(|wanted| wanted.name() == k.name()))
            .map(|k| (k.name().to_owned(), values[k.name()].clone()))
            .collect();
        emit(Value::Object(selected), output, "config.get");
        return Ok(());
    }
    let request = match &command {
        Commands::Status => Some(("daemon.status", json!({}))),
        Commands::Models
        | Commands::Model {
            command: ModelCommand::List,
        } => Some(("model.list", json!({}))),
        Commands::Model {
            command: ModelCommand::Pull { model, .. },
        } => Some((
            "model.helper_action",
            // Reached only after confirm_pull(); `confirmation` carries the confirmed model ID
            // (IPC 1.1 optional field).
            json!({"component":"ollamaPuller","action":"pull","value":model,"confirmation":model}),
        )),
        Commands::Model {
            command: ModelCommand::PullStatus,
        } => Some((
            "model.helper_state",
            json!({"component":"ollamaPuller","offset":0,"retain_models":false}),
        )),
        Commands::Cancel { run_id } => Some(("run.cancel", json!({"run_id":run_id}))),
        Commands::Config {
            command: Some(ConfigCommand::Set { key, value }),
        } => Some(("desktop.setting", json!({"key":key.name(),"value":value}))),
        Commands::Session { command } => Some(match command {
            SessionCommand::Create { title } => ("session.create", json!({"title":title})),
            SessionCommand::Show { session_id } => {
                ("session.attach", json!({"session_id":session_id}))
            }
            SessionCommand::History { session_id } => {
                ("session.messages", json!({"session_id":session_id}))
            }
            SessionCommand::Rename { session_id, title } => {
                conversation_action("renameConversation", session_id, json!([session_id, title]))
            }
            SessionCommand::Archive { session_id, undo } => conversation_action(
                if *undo {
                    "unarchiveConversation"
                } else {
                    "archiveConversation"
                },
                session_id,
                json!([session_id]),
            ),
            SessionCommand::Pin { session_id, undo } => conversation_action(
                if *undo {
                    "unpinConversation"
                } else {
                    "pinConversation"
                },
                session_id,
                json!([session_id]),
            ),
            SessionCommand::Delete { session_id, .. } => conversation_action(
                "requestPermanentDeleteConversation",
                session_id,
                json!([session_id]),
            ),
        }),
        Commands::Sessions => Some(("session.list", json!({}))),
        Commands::Workspace {
            command: WorkspaceCommand::List,
        }
        | Commands::Provider {
            command: ProviderCommand::List,
        } => Some(("terminal.state", json!({}))),
        Commands::Workspace {
            command: WorkspaceCommand::Select { workspace_id },
        } => Some(("workspace.select", json!({"workspace_id":workspace_id}))),
        Commands::Workspace {
            command: WorkspaceCommand::Root { workspace_id, path },
        } => Some((
            "workspace.root",
            json!({"workspace_id":workspace_id,"path":path}),
        )),
        Commands::Provider {
            command: ProviderCommand::Refresh,
        } => Some((
            "desktop.action",
            json!({"action":"refreshModelDiscovery","arguments":[],"session_id":""}),
        )),
        Commands::Changes { session_id } => {
            Some(("workspace.changes", json!({"session_id":session_id})))
        }
        Commands::Undo { session_id } => Some(("agent.undo", json!({"session_id":session_id}))),
        Commands::Workspace {
            command: WorkspaceCommand::Create { name, template },
        } => Some(("workspace.create", json!({"name":name,"template":template}))),
        Commands::Provider {
            command: ProviderCommand::Select { provider },
        } => Some(("provider.select", json!({"provider_id":provider}))),
        Commands::Provider {
            command: ProviderCommand::Endpoint { provider, url },
        } => Some((
            "desktop.setting",
            json!({"key":provider.setting(),"value":url}),
        )),
        Commands::Shutdown => Some(("daemon.shutdown", json!({}))),
        Commands::Model {
            command: ModelCommand::Current,
        } => Some(("model.current", json!({}))),
        Commands::Model {
            command: ModelCommand::Select { provider, model },
        } => Some((
            "model.select",
            json!({"provider_id":provider,"model_id":model}),
        )),
        _ => None,
    };
    if let Some((name, payload)) = request {
        let response = client.request(name, payload)?;
        let operation: sentinel_ipc::contract::ResponsePayload =
            serde_json::from_value(json!({"name":name,"payload":&response}))
                .map_err(|error| Error::Protocol(error.to_string()))?;
        if matches!(
            operation,
            sentinel_ipc::contract::ResponsePayload::DesktopSetting { accepted: false }
                | sentinel_ipc::contract::ResponsePayload::ModelHelperAction { accepted: false }
                | sentinel_ipc::contract::ResponsePayload::RunCancel { accepted: false }
                | sentinel_ipc::contract::ResponsePayload::DesktopAction {
                    accepted: false,
                    ..
                }
        ) {
            return Err(Error::Remote("operation-rejected".into()));
        }
        // Both list commands read terminal.state; text output shows only their part.
        let shown = match &command {
            Commands::Workspace {
                command: WorkspaceCommand::List,
            } => "workspace.list",
            Commands::Provider {
                command: ProviderCommand::List,
            } => "provider.list",
            _ => name,
        };
        // Machine formats keep the IPC name they have always carried.
        emit(
            response,
            output,
            if output == Output::Text { shown } else { name },
        );
        return Ok(());
    }
    if matches!(command, Commands::Doctor) {
        let status = client.request("daemon.status", json!({}))?;
        let state = client.request("terminal.state", json!({}))?;
        // Programs, sandbox and provider as the daemon sees them; older daemons lack it.
        let machine = client
            .request("daemon.doctor", json!({}))
            .unwrap_or_else(|e| json!({"error": e.to_string()}));
        let executable = std::env::current_exe().ok();
        let on_path = std::env::var_os("PATH").is_some_and(|paths| {
            std::env::split_paths(&paths).any(|p| {
                executable
                    .as_ref()
                    .is_some_and(|e| e.parent() == Some(p.as_path()))
            })
        });
        emit(
            json!({"schema_version":1,"connection":"connected","daemon":status,"machine":machine,"terminal":state,"installation":{"executable":executable,"executable_directory_on_path":on_path},"unsupported":["context compaction"]}),
            output,
            "doctor",
        );
        return Ok(());
    }
    let session = if let Some(id) = task.and_then(|task| task.session.as_ref()) {
        client.request("session.attach", json!({"session_id":id}))?
    } else {
        client.request(
            "session.create",
            json!({"title":text.chars().take(80).collect::<String>()}),
        )?
    };
    let sid = session["session_id"]
        .as_str()
        .ok_or_else(|| Error::Protocol("missing session id".into()))?;
    let active: Arc<Mutex<Option<String>>> = Arc::new(Mutex::new(None));
    let interrupted = Arc::new(AtomicBool::new(false));
    let cancel_signal = interrupted.clone();
    let cancel = active.clone();
    let control_socket = socket.clone();
    ctrlc::set_handler(move || {
        cancel_signal.store(true, Ordering::SeqCst);
        if let Some(id) = cancel.lock().unwrap().clone()
            && let Ok(mut control) = Client::connect(&control_socket, "sentinel-cli-cancel")
        {
            let _ = control.request("run.cancel", json!({"run_id":id}));
        }
    })
    .map_err(|e| Error::Protocol(e.to_string()))?;
    client.set_read_timeout(None)?;
    let start = client.request(
        if matches!(command, Commands::Chat(_)) {
            "chat.send"
        } else {
            "agent.start"
        },
        json!({"session_id":sid,"text":text}),
    )?;
    let run_id = start["run_id"]
        .as_str()
        .filter(|id| !id.is_empty())
        .ok_or_else(|| Error::Protocol("missing run id".into()))?;
    if start["session_id"].as_str() != Some(sid) {
        return Err(Error::Protocol("started session identity mismatch".into()));
    }
    *active.lock().unwrap() = Some(run_id.to_owned());
    if interrupted.load(Ordering::SeqCst) {
        client.request("run.cancel", json!({"run_id":start["run_id"]}))?;
    }
    // One long-lived stdin reader for approval prompts; stale lines are discarded whenever a
    // new prompt is shown, so input typed for an expired approval never answers a later one.
    // Each line is stamped with the prompt generation current when read_line returned, and
    // only lines stamped with the open prompt's generation can answer it. This also rejects a
    // line already read (or blocked on the full channel) before the prompt appeared.
    let prompt_generation = Arc::new(std::sync::atomic::AtomicU64::new(0));
    let mut input: Option<std::sync::mpsc::Receiver<(u64, io::Result<String>)>> = None;
    let mut pending: Option<(Value, u64)> = None;
    let mut cancel_sent = false;
    loop {
        let event = if let Some((approval, generation)) = pending.clone() {
            if interrupted.load(Ordering::SeqCst) {
                // The Ctrl+C handler cancels over a second connection, which can be refused at
                // daemon capacity; also cancel on this connection, then await the terminal event.
                if !cancel_sent {
                    cancel_sent = true;
                    let _ = client.request("run.cancel", json!({"run_id":run_id}));
                }
                pending = None;
                continue;
            }
            let answer = match input.as_ref().map(|rx| rx.try_recv()) {
                Some(Ok((stamp, _))) if stamp != generation => continue,
                Some(Ok((_, line))) => Some(line.map_err(|e| Error::Protocol(e.to_string()))?),
                Some(Err(std::sync::mpsc::TryRecvError::Disconnected)) => Some(String::new()),
                Some(Err(std::sync::mpsc::TryRecvError::Empty)) | None => None,
            };
            if let Some(line) = answer {
                pending = None;
                let allow = line.trim().eq_ignore_ascii_case("y");
                match client.request("approval.respond",json!({"run_id":approval["run_id"],"approval_id":approval["approval_id"],"allow":allow})) {
                    Ok(_) => {}
                    // Resolved elsewhere (expiry, another client, cancellation) meanwhile.
                    Err(Error::Remote(code)) if code == "invalid-approval" => {
                        eprintln!("Approval is no longer pending; the answer was not sent.");
                    }
                    Err(error) => return Err(error),
                }
                continue;
            }
            // Keep consuming daemon events while the prompt is open.
            match client.next_event_within(std::time::Duration::from_millis(100))? {
                Some(event) => event,
                None => continue,
            }
        } else {
            client.next_event()?
        };
        // Attach/start may queue events from a previous run or another client.
        // Only this acknowledged run can approve, stream or finish this command.
        if event.payload["session_id"].as_str() != Some(sid)
            || event.payload["run_id"].as_str() != Some(run_id)
        {
            continue;
        }
        if output == Output::StreamJson {
            println!("{}", serde_json::to_string(&event).unwrap());
        }
        if event.name == "approval.requested" {
            if pending.take().is_some() {
                eprintln!();
            }
            eprintln!(
                "Approval required: {} — {}",
                event.payload["tool"], event.payload["resources"]
            );
            if io::stdin().is_terminal() {
                let stamps = prompt_generation.clone();
                let rx = input.get_or_insert_with(|| {
                    // Unbounded, so the reader never blocks in send(): lines are read and stamped
                    // as soon as they are typed, not when a later prompt drains the channel.
                    let (sender, receiver) = std::sync::mpsc::channel();
                    std::thread::spawn(move || {
                        loop {
                            let mut line = String::new();
                            let result = io::stdin().read_line(&mut line);
                            let stamp = stamps.load(Ordering::SeqCst);
                            let eof = matches!(result, Ok(0) | Err(_));
                            if sender.send((stamp, result.map(|_| line))).is_err() || eof {
                                break;
                            }
                        }
                    });
                    receiver
                });
                let generation = prompt_generation.fetch_add(1, Ordering::SeqCst) + 1;
                while rx.try_recv().is_ok() {}
                eprint!("Allow? [y/N] ");
                let _ = io::stderr().flush();
                pending = Some((event.payload.clone(), generation));
            } else {
                // Non-interactive input denies by default, as before.
                client.request("approval.respond",json!({"run_id":event.payload["run_id"],"approval_id":event.payload["approval_id"],"allow":false}))?;
            }
            continue;
        }
        if ["run.completed", "run.failed", "run.cancelled"].contains(&event.name.as_str()) {
            if pending.take().is_some() {
                eprintln!("\nApproval is no longer pending: {}", event.name);
            }
            *active.lock().unwrap() = None;
            if output == Output::Json && event.name == "run.completed" {
                println!("{}", event.payload);
            } else if output == Output::Text {
                println!("{}", event.payload["text"].as_str().unwrap_or(""));
            }
            if event.name == "run.cancelled" {
                return Err(Error::Cancelled);
            }
            if event.name == "run.failed" {
                return Err(Error::from_run_detail(
                    event.payload["detail"].as_str().unwrap_or(""),
                ));
            }
            return Ok(());
        }
    }
}
