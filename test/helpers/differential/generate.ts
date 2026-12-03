import { Random } from './random.js';

// Generates bash scripts whose only commands are `c <id> <args…>`, a logging function the oracle
// defines, and in which every such command runs exactly once. Comparing the commands bash runs with
// the commands the syntax tree shows then checks where the parser draws the line between code and
// data (heredoc bodies, quotes, comments, substitutions) and how it splits words. Text that looks
// like a command uses `d` ids; whether one runs (a substitution in an unquoted heredoc body) or not
// (quotes, comments, quoted heredoc bodies) is left to bash.
export function generateScript(seed: number): string {
  return new ScriptGenerator(seed).script();
}

const MaxDepth = 3;

class ScriptGenerator {
  private readonly random: Random;
  private output = '';
  // Heredoc bodies wait for the next newline at their substitution depth, as bash reads them.
  private readonly pendingHeredocs: Heredoc[][] = [[]];
  // Bodies queued on a line whose heredoc ends at a line holding the substitution's `)`: bash reads them
  // right after that line, at the next newline whatever its depth.
  private readonly deferredHeredocs: Heredoc[] = [];
  private nextCommandId = 0;
  private nextDataId = 0;
  private nextFunctionId = 0;
  // Inside backquotes, newlines are avoided except before heredoc bodies, whose lines avoid backslashes
  // and backquotes, which would need nested quoting.
  private inBackquotes = false;
  // Where words inside the backquotes may hold the backslashes that bash removes there, whether the
  // backquotes are inside double quotes, where bash also removes the one before `"`.
  private backquoteEscapes: 'none' | 'plain' | 'quoted' = 'none';
  // Words without quotes, expansions, or line continuations, where those would change how bash reads
  // them.
  private plainWords = 0;
  // After a quoted delimiter, bash does not join the line that ends a body at the substitution's `)`, so
  // a deferred body follows the line's first newline even after a backslash or inside quotes, and bash
  // reads the body lines after it as code, whose words the oracle cannot count; the line then stays
  // unbroken up to its newline.
  private unjoinedClosingLine = false;
  private heredocsDisabled = 0;
  private substitutionsDisabled = 0;
  // Whether the last statement emitted is a compound command, after which bash reads a reserved
  // word without a separator.
  private endsWithCompound = false;

  constructor(seed: number) {
    this.random = new Random(seed);
  }

  script(): string {
    const count = 1 + this.random.int(5);
    for (let index = 0; index < count; index++) {
      this.statement(0);
      this.terminator();
    }
    this.newline();
    return this.output;
  }

  private emit(text: string): void {
    this.output += text;
  }

  private newline(): void {
    this.emit('\n');
    this.unjoinedClosingLine = false;
    const pending = this.pendingHeredocs.at(-1) ?? [];
    for (const { body } of [...this.deferredHeredocs.splice(0), ...pending.splice(0)]) this.emit(body);
  }

  // Separates or ends a statement; a newline also starts the bodies of pending heredocs.
  private terminator(): void {
    switch (this.random.int(5)) {
      case 0: {
        this.emit(';');
        this.newline();
        break;
      }
      case 1: {
        this.emit(' &');
        this.newline();
        break;
      }
      case 2: {
        this.emit(this.random.pick(['; ', ' & ']));
        break;
      }
      case 3: {
        // A comment ends at the newline even after a backslash.
        this.emit(' # ');
        this.emit(this.dataText());
        if (this.random.chance(0.3)) this.emit(' \\');
        this.newline();
        break;
      }
      default: {
        this.newline();
      }
    }
  }

  // A space between words, sometimes a tab or continued onto the next line.
  private space(): void {
    const continued =
      this.random.chance(0.08) && !this.inBackquotes && this.plainWords === 0 && !this.unjoinedClosingLine;
    this.emit(continued ? this.random.pick([' \\\n', ' \\\n\\\n']) : this.random.pick([' ', ' ', ' ', '\t', '  ']));
  }

  // After `|`, `&&`, and `||`, a newline continues the list, and heredoc bodies start after it.
  private operatorSpace(): void {
    if (this.newlineAllowed() && this.random.chance(0.15)) this.newline();
    else this.space();
  }

  private commandId(): string {
    return `k${this.nextCommandId++}`;
  }

  // Looks like a command for a reader who mistakes data for code; bash decides whether it runs.
  private dataText(): string {
    const id = `d${this.nextDataId++}`;
    return this.random.pick([`c ${id}`, `c ${id}; c ${id}x`, `$(c ${id})`, `\`c ${id}\``, `c ${id} | c ${id}y`]);
  }

  private statement(depth: number): void {
    const kinds = depth >= MaxDepth ? ['simple'] : StatementKinds;
    switch (this.random.pick(kinds)) {
      case 'pipeline': {
        this.simpleCommand(depth);
        this.emit(this.random.pick([' |', ' |&', '|']));
        this.operatorSpace();
        this.simpleCommand(depth);
        break;
      }
      case 'and': {
        this.simpleCommand(depth);
        this.emit(' &&');
        this.operatorSpace();
        this.statement(depth + 1);
        break;
      }
      case 'or': {
        // `!` makes the left side fail, so the right side runs.
        this.emit('! ');
        this.simpleCommand(depth);
        this.emit(' ||');
        this.operatorSpace();
        this.statement(depth + 1);
        break;
      }
      case 'subshell': {
        this.emit('( ');
        this.list(depth + 1);
        this.emit(' )');
        this.endsWithCompound = true;
        break;
      }
      case 'group': {
        this.emit('{ ');
        this.list(depth + 1);
        this.close('}');
        this.endsWithCompound = true;
        break;
      }
      case 'if': {
        this.emit('if ');
        this.condition(depth);
        this.close('then ');
        this.list(depth + 1);
        this.close('fi');
        this.endsWithCompound = true;
        break;
      }
      case 'for': {
        this.emit('for v in 1; do ');
        this.list(depth + 1);
        this.close('done');
        this.endsWithCompound = true;
        break;
      }
      case 'while': {
        this.emit('while ');
        this.condition(depth);
        this.close('do ');
        this.list(depth + 1);
        this.emit('; break; done');
        this.endsWithCompound = true;
        break;
      }
      case 'case': {
        this.emit(this.random.pick(['case a in a) ', 'case a in (a) ', 'case a in b|a) ', 'case "a" in *) ']));
        this.list(depth + 1);
        if (this.newlineAllowed() && this.random.chance(0.3)) {
          this.emit(' ;;');
          this.newline();
          this.emit('esac');
        } else if (this.endsWithCompound && this.random.chance(0.4)) {
          // The last item needs no `;;` before `esac`.
          this.emit(' esac');
        } else {
          this.emit(this.random.pick([' ;; esac', ';; esac']));
        }
        this.endsWithCompound = true;
        break;
      }
      case 'function': {
        const name = `f${this.nextFunctionId++}`;
        this.emit(this.random.chance(0.5) ? `${name}() { ` : `function ${name} { `);
        this.list(depth + 1);
        this.close('}');
        this.emit(`; ${name}`);
        this.endsWithCompound = false;
        break;
      }
      case 'else': {
        // The condition fails, so the else (or elif) branch runs.
        this.emit('if ! ');
        this.simpleCommand(depth);
        this.emit('; then ');
        this.emit(this.random.chance(0.5) ? ':' : '(:)');
        this.endsWithCompound = this.output.endsWith(')');
        if (this.random.chance(0.5)) {
          this.close('else ');
        } else {
          this.close('elif ');
          this.condition(depth);
          this.close('then ');
        }
        this.list(depth + 1);
        this.close('fi');
        this.endsWithCompound = true;
        break;
      }
      case 'until': {
        this.emit('until ! ');
        this.simpleCommand(depth);
        this.emit('; do ');
        this.list(depth + 1);
        this.emit('; break; done');
        this.endsWithCompound = true;
        break;
      }
      case 'fallthrough': {
        // `;&` runs the next item's body; `;;&` tests the next pattern, which matches too.
        this.emit('case a in a) ');
        this.list(depth + 1);
        this.emit(this.random.pick([' ;& b) ', ' ;;& a) ']));
        this.list(depth + 1);
        this.emit(' ;; esac');
        this.endsWithCompound = true;
        break;
      }
      case 'test': {
        this.emit(this.random.pick(['[[ -n x && a == a ]] && ', '(( 1 + 1 )) && ', '[[ -z "y" ]] || ']));
        this.statement(depth + 1);
        break;
      }
      case 'regex': {
        // The right side of `=~` expands its substitutions, which print nothing, so each regex matches `a`;
        // a group holds blanks.
        this.emit('[[ a =~ ');
        if (this.random.chance(0.2)) {
          this.emit('^(a|');
          this.backquoted();
          this.emit('x)$');
        } else {
          const [open, close] = this.random.pick([
            ['a|<(', ')'],
            ['^(a|b $(', '))'],
            ['"$(', ')"a'],
            ['a|( $(', ') )'],
          ] as const);
          this.emit(open);
          this.regexSubstitutionBody(depth);
          this.emit(close);
        }
        this.emit(' ]] && ');
        this.statement(depth + 1);
        break;
      }
      case 'time': {
        this.emit(this.random.pick(['time ', 'time -p ']));
        this.simpleCommand(depth);
        break;
      }
      case 'declaration': {
        // Only the substitution in the value runs.
        this.emit(`${this.random.pick(['export', 'declare', 'readonly', 'W=b'])} V${this.nextFunctionId++}=`);
        const array = this.random.chance(0.3);
        const quoted = this.random.chance(0.5);
        this.emit(`${array ? '(x ' : ''}${quoted ? '"$(' : '$('}`);
        this.substitutionBody(depth);
        this.emit(`${quoted ? ')"' : ')'}${array ? ' y)' : ''}`);
        this.endsWithCompound = false;
        break;
      }
      default: {
        this.simpleCommand(depth);
      }
    }
  }

  // One or more statements that run in order; used inside compound commands.
  private list(depth: number): void {
    const count = 1 + this.random.int(2);
    for (let index = 0; index < count; index++) {
      if (index > 0) {
        if (!this.newlineAllowed() || this.random.chance(0.6)) this.emit('; ');
        else this.newline();
      }
      this.statement(depth);
    }
  }

  // A condition that succeeds: a simple command, or one in a subshell, after which `then` or `do`
  // needs no separator.
  private condition(depth: number): void {
    if (this.random.chance(0.3)) {
      this.emit('( ');
      this.simpleCommand(depth);
      this.emit(' )');
      this.endsWithCompound = true;
    } else {
      this.simpleCommand(depth);
    }
  }

  // Emits a reserved word that continues or ends a compound command, sometimes without a separator
  // after a compound command, as bash allows (`(c k1) fi`, `(c k2)done`).
  private close(word: string): void {
    if (!this.endsWithCompound || this.random.chance(0.5)) this.emit(`; ${word}`);
    else this.emit(this.output.endsWith(')') && this.random.chance(0.5) ? word : ` ${word}`);
  }

  // Bash 5.2 drops a `;` on the line after a heredoc inside a command substitution, so substitutions
  // stay on one line until the bodies of their heredocs, right before the closer.
  private newlineAllowed(): boolean {
    return this.pendingHeredocs.length === 1;
  }

  private simpleCommand(depth: number): void {
    if (this.random.chance(0.15)) this.emit(`V=${this.literalWord()} `);
    this.emit(`c ${this.commandId()}`);
    const argumentCount = this.random.int(4);
    for (let index = 0; index < argumentCount; index++) {
      this.space();
      this.argument(depth);
    }
    const redirectionCount = this.random.int(3);
    for (let index = 0; index < redirectionCount; index++) {
      this.space();
      this.redirection(depth);
    }
    this.endsWithCompound = false;
  }

  // Every argument yields exactly one word for the command, so argument lists line up.
  private argument(depth: number): void {
    if (this.backquoteEscapes !== 'none' && this.plainWords === 0 && this.random.chance(0.3)) {
      // Bash removes the backslash before `$` and halves the backslashes before it, so these run a command,
      // expand, or keep a literal `$`.
      this.emit(
        this.random.pick([
          `"\\$(c ${this.commandId()})"`,
          String.raw`\"\$(c ${this.commandId()})\"`,
          String.raw`a\$X`,
          String.raw`\$((1 + 2))`,
          String.raw`\\$X`,
          String.raw`\\\$X`,
          String.raw`\\\\$X`,
          String.raw`"\\$X"`,
          String.raw`"a \$X"`,
          // One word inside double quotes, where the backslashes are removed, and two elsewhere.
          this.backquoteEscapes === 'quoted' ? String.raw`\"x  y\"` : String.raw`\"x\"`,
        ])
      );
      return;
    }
    if (this.inBackquotes || this.plainWords > 0) {
      // Quotes and backslashes inside backquotes follow extra rules; plain words keep the check simple.
      // Other callers need words that bash reads as written.
      this.emit(this.random.chance(0.5) ? this.literalWord() : `'c d${this.nextDataId++}'`);
      return;
    }
    const substitutions = depth < MaxDepth && this.substitutionsDisabled === 0;
    switch (this.random.int(substitutions ? 10 : 6)) {
      case 0: {
        this.emit(`'${this.dataText().replaceAll("'", '')}'`);
        break;
      }
      case 1: {
        this.emit(`"${this.escapeDoubleQuoted(this.dataText())}"`);
        break;
      }
      case 2: {
        this.emit(
          `$'${this.random.pick([String.raw`a\tb`, String.raw`x\x41y`, String.raw`it\'s`, String.raw`a\\b`, String.raw`\n`])}'`
        );
        break;
      }
      case 3: {
        const words = [
          String.raw`a\ b`,
          String.raw`\$x`,
          String.raw`\#y`,
          String.raw`a\;b`,
          String.raw`\"q\"`,
          String.raw`\'`,
          'a#b',
          'x=y',
          '--opt=v',
          'ab\\\ncd',
          'ab\\\n\\\ncd',
          '"a\\\nb"',
          "'a\\\nb'",
          "'\\\n'",
          String.raw`a\\`,
          String.raw`"\\"`,
        ];
        this.emit(this.random.pick(this.unjoinedClosingLine ? words.filter((word) => !word.includes('\n')) : words));
        break;
      }
      case 4: {
        this.emit(`${this.literalWord()}"${this.escapeDoubleQuoted(this.dataText())}"'x'`);
        break;
      }
      case 5: {
        if (this.random.chance(0.15)) {
          // Bash ends backquotes at the backquote inside the quote and reports the unterminated quote
          // when it runs the substitution; the text after it is still code.
          this.emit(this.random.pick(['"`: \'`"', '"`\'`"']));
          break;
        }
        if (substitutions && this.random.chance(0.4)) {
          // Both expand, so the substitution runs.
          const [open, close] = this.random.pick([
            ['"${X:-$(', ')}"'],
            ['"$(( $(', ') + 1 ))"'],
          ] as const);
          this.emit(open);
          this.substitutionBody(depth);
          this.emit(close);
          break;
        }
        this.emit(this.random.pick(['"$((1 + 2))"', '"${X:-d}"', '$((3*4))', '"$*"']));
        break;
      }
      case 6: {
        this.emit('"$(');
        this.substitutionBody(depth);
        this.emit(')"');
        break;
      }
      case 7: {
        // A word part right before it joins the same word.
        if (this.random.chance(0.3)) this.emit(this.literalWord());
        this.emit(this.random.chance(0.7) ? '<(' : '>(');
        this.substitutionBody(depth);
        this.emit(')');
        break;
      }
      case 8: {
        if (this.random.chance(0.5)) {
          this.emit('"');
          this.backquoted('quoted');
          this.emit('"');
        } else {
          // The substitution prints nothing, so the word part keeps the word.
          this.emit(this.literalWord());
          this.backquoted('plain');
        }
        break;
      }
      default: {
        this.emit(this.literalWord());
      }
    }
  }

  // A simple command in backquotes, whose heredocs end inside them.
  private backquoted(escapes: 'none' | 'plain' | 'quoted' = 'none'): void {
    this.emit('`');
    this.inBackquotes = true;
    this.backquoteEscapes = escapes;
    // Bash reads a deferred body right after its line, while the backquotes' end would cut it short
    // for the parser.
    const heredocs = this.deferredHeredocs.length === 0;
    if (!heredocs) this.heredocsDisabled++;
    this.pendingHeredocs.push([]);
    this.statement(MaxDepth);
    if ((this.pendingHeredocs.at(-1)?.length ?? 0) > 0) {
      this.newline();
      // The delimiter may end right before the closing backquote.
      if (this.random.chance(0.5)) this.output = this.output.slice(0, -1);
    }
    this.pendingHeredocs.pop();
    if (!heredocs) this.heredocsDisabled--;
    this.inBackquotes = false;
    this.backquoteEscapes = 'none';
    this.emit('`');
  }

  // The body of `$(…)` or `<(…)`: its heredocs end inside it, so a newline precedes the closer when
  // one is pending. Bash also ends a body at a line that starts with its delimiter and holds the `)`,
  // and then reads the rest of that line, without its line continuations unless the delimiter is
  // quoted, after the bodies still queued on the line.
  // Bash 5.2 drops the second and later `;` after a heredoc inside a command substitution, so a
  // substitution holds heredocs only as a lone simple command without nested substitutions.
  private substitutionBody(depth: number): void {
    this.pendingHeredocs.push([]);
    const start = this.output.length;
    if (this.random.chance(0.4)) {
      this.substitutionsDisabled++;
      this.simpleCommand(depth + 1);
      this.substitutionsDisabled--;
    } else {
      this.heredocsDisabled++;
      this.statement(depth + 1);
      this.heredocsDisabled--;
    }
    // `$((` starts an arithmetic expansion unless bash fails to parse one, which the grammar does not model.
    if (this.output[start] === '(') this.output = `${this.output.slice(0, start)} ${this.output.slice(start)}`;
    const pending = this.pendingHeredocs.at(-1) ?? [];
    if (pending.length > 0 && this.random.chance(0.3)) {
      const closing = this.random.int(pending.length);
      // After a quoted delimiter the line is not joined, so the `)` must stay on it.
      const plain = pending[closing]?.quoted ?? false;
      const deferred = pending.splice(closing + 1);
      this.newline();
      // The last body emitted ends with its delimiter line, which now continues up to the closer.
      this.output = this.output.slice(0, -1);
      this.deferredHeredocs.push(...deferred);
      if (plain && deferred.length > 0) this.unjoinedClosingLine = true;
      if (this.random.chance(0.6)) {
        this.emit(' ');
        this.heredocsDisabled++;
        this.substitutionsDisabled++;
        if (plain) this.plainWords++;
        this.simpleCommand(depth + 1);
        if (plain) this.plainWords--;
        this.substitutionsDisabled--;
        this.heredocsDisabled--;
      }
    } else if (pending.length > 0) {
      this.newline();
    }
    this.pendingHeredocs.pop();
  }

  // Bash 5.2 parses a substitution inside the right side of `=~` in part as a regex, rejecting a
  // `case` or mangling a quoted argument, so its body is a simple command with plain words.
  private regexSubstitutionBody(depth: number): void {
    this.pendingHeredocs.push([]);
    this.plainWords++;
    this.simpleCommand(depth + 1);
    this.plainWords--;
    if ((this.pendingHeredocs.at(-1)?.length ?? 0) > 0) this.newline();
    this.pendingHeredocs.pop();
  }

  private redirection(depth: number): void {
    const canHeredoc = this.heredocsDisabled === 0;
    switch (this.random.int(canHeredoc ? 4 : 2)) {
      case 0: {
        this.emit(
          this.random.pick([
            '>/dev/null',
            '2>/dev/null',
            '>> /dev/null',
            '2>&1',
            '</dev/null',
            '&>/dev/null',
            '&>> /dev/null',
            '>&2',
            '1>&2',
            '3>/dev/null',
            '>| /dev/null',
            '<> /dev/null',
            '{fd}>/dev/null',
            '{fd}<>/dev/null',
            '{fd}>&2',
          ])
        );
        break;
      }
      case 1: {
        if (depth < MaxDepth && this.substitutionsDisabled === 0 && this.random.chance(0.3)) {
          this.emit('<<< "$(');
          this.substitutionBody(depth);
          this.emit(')"');
          break;
        }
        // A backquote ends backquotes even inside single quotes.
        const data = this.dataText().replaceAll(this.inBackquotes ? /['`]/gu : /'/gu, '');
        this.emit(`<<< ${this.random.pick(['word', `'${data}'`, '"x y"'])}`);
        break;
      }
      default: {
        this.heredoc(depth);
      }
    }
  }

  private heredoc(depth: number): void {
    const indent = this.random.chance(0.3);
    const [word, delimiter, quoted] = this.random.pick(HeredocDelimiters);
    this.emit(`${this.random.chance(0.2) ? '{fd}' : ''}${indent ? '<<-' : '<<'}${word}`);
    let body = '';
    const lineCount = this.random.int(4);
    for (let index = 0; index < lineCount; index++) {
      const line = this.inBackquotes
        ? this.backquotedHeredocLine(delimiter)
        : this.heredocLine(delimiter, quoted, indent, depth);
      // A continued last line would join the terminator, leaving the heredoc open to the end of input.
      body += `${index === lineCount - 1 && !quoted ? line.replace(/\\$/u, '') : line}\n`;
    }
    body += `${this.heredocTerminator(delimiter, quoted, indent)}\n`;
    this.pendingHeredocs.at(-1)?.push({ body, quoted });
  }

  private heredocLine(delimiter: string, quoted: boolean, indent: boolean, depth: number): string {
    const tab = indent && this.random.chance(0.5) ? '\t' : '';
    switch (this.random.int(9)) {
      case 0: {
        // Unquoted, this runs; quoted, it is data. The id is fresh either way and bash decides.
        return `${tab}x $(c ${this.commandId()}) y`;
      }
      case 1: {
        return `${tab}\`c ${this.commandId()}\``;
      }
      case 2: {
        // Looks like the delimiter but is not the whole line.
        return `${tab}${this.random.pick([`${delimiter} `, ` ${delimiter}`, `${delimiter}x`, `x${delimiter}`, `${delimiter}\r`])}`;
      }
      case 3: {
        // A continued line: unquoted bodies join it with the next line.
        return `${tab}${this.dataText()} \\`;
      }
      case 4: {
        return this.random.chance(0.5)
          ? `${tab}\\${delimiter}`
          : `${tab}\\$(c d${this.nextDataId++}) \\\`c d${this.nextDataId++}\\\``;
      }
      case 5: {
        return depth < MaxDepth && !quoted ? `${tab}\${X:-$(c ${this.commandId()})}` : `${tab}$X \\$Y`;
      }
      case 6: {
        // A CRLF line ending leaves a CR in the line.
        return `${tab}${this.dataText()}\r`;
      }
      default: {
        return `${tab}${this.dataText()}`;
      }
    }
  }

  private backquotedHeredocLine(delimiter: string): string {
    switch (this.random.int(4)) {
      case 0: {
        return `x $(c ${this.commandId()}) y`;
      }
      case 1: {
        return this.random.pick([`${delimiter} `, ` ${delimiter}`, `${delimiter}x`, `x${delimiter}`, `${delimiter}\r`]);
      }
      default: {
        const id = `d${this.nextDataId++}`;
        return this.random.pick([`c ${id}`, `c ${id}; c ${id}x`, `$(c ${id})`, `c ${id} | c ${id}y`]);
      }
    }
  }

  private heredocTerminator(delimiter: string, quoted: boolean, indent: boolean): string {
    const tabs = indent ? this.random.pick(['', '\t', '\t\t']) : '';
    if (!quoted && delimiter.length > 1 && this.random.chance(0.3)) {
      // An unquoted body joins a backslash-newline before comparing a line with the delimiter.
      const split = 1 + this.random.int(delimiter.length - 1);
      return `${tabs}${delimiter.slice(0, split)}\\\n${delimiter.slice(split)}`;
    }
    return `${tabs}${delimiter}`;
  }

  private literalWord(): string {
    return this.random.pick([
      'a',
      'b1',
      'foo.txt',
      '/tmp/x',
      '-n',
      '42',
      'x-y_z',
      '@',
      '%',
      '+',
      'a,b',
      'a:b',
      'ü',
      '日本',
      // Bash splits words only at a space, a tab, or a newline; other whitespace stays in the word,
      // including the CR that a CRLF line ending leaves at the end of a line's last word.
      'a\rb',
      'x\r',
      'a\vb',
      'a\fb',
      'a\u00A0b',
      'a\u3000b',
      // Reserved words are plain words after a command's first word.
      'if',
      'then',
      'do',
      'done',
      'fi',
      'esac',
      'in',
      '{',
      '}',
      '!',
      'time',
    ]);
  }

  private escapeDoubleQuoted(text: string): string {
    return text.replaceAll(/[$`"\\]/gu, (character) => `\\${character}`);
  }
}

interface Heredoc {
  body: string;
  quoted: boolean;
}

const StatementKinds = [
  'simple',
  'simple',
  'simple',
  'pipeline',
  'and',
  'or',
  'subshell',
  'group',
  'if',
  'else',
  'for',
  'while',
  'until',
  'case',
  'fallthrough',
  'function',
  'test',
  'regex',
  'time',
  'declaration',
] as const;

// [word as written, delimiter after quote removal, whether any quoting makes the body literal]
const HeredocDelimiters: readonly (readonly [string, string, boolean])[] = [
  ['EOF', 'EOF', false],
  ['END_1', 'END_1', false],
  ['X', 'X', false],
  [' EOF', 'EOF', false],
  ["'EOF'", 'EOF', true],
  ['"EOF"', 'EOF', true],
  ['E"O"F', 'EOF', true],
  [String.raw`\EOF`, 'EOF', true],
  ["'E O'", 'E O', true],
];
