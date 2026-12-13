#!/usr/bin/env python3
"""
Checks C sources against the code style rules in CLAUDE.md that the compiler
and cppcheck don't cover. Run by the build (cmake/Checks.cmake).

    python -I tools/check-style.py include src

Prints one line per violation (file:line: message) and exits with 1 if any.

Rules checked (numbers as in CLAUDE.md):
  1  every if / else / for / while / do body is a { } block
  2  an opening brace is never on a line of its own: it ends the line of the
     function definition (or statement) it belongs to
  3  every function definition has a /** ... */ docblock: a description,
     @param for each parameter, @return if it returns a value; no empty
     line between the description and the tags
  6  a paragraph inside a function has at most 8 lines of code; lines with
     only a brace, comments and the lines of an initializer do not count
  8  no else after a block that ends in return, continue or break; a loop
     whose whole body is one if skips with continue instead
"""
import os
import re
import sys

KEYWORD_PAREN = re.compile(r'\b(if|for|while)\s*\(')
KEYWORD_BARE  = re.compile(r'\b(else|do)\b')


def code_of(line, in_comment):
    """Returns (line with comments removed and literals blanked, in_comment)."""
    out, i, n = [], 0, len(line)
    while i < n:
        if in_comment:
            j = line.find('*/', i)
            if j < 0:
                return ''.join(out), True
            i, in_comment = j + 2, False
            out.append(' ')
            continue
        if line.startswith('//', i):
            break
        if line.startswith('/*', i):
            in_comment = True
            i += 2
            continue
        c = line[i]
        if c in '"\'':
            j = i + 1
            while j < n and line[j] != c:
                j += 2 if line[j] == '\\' else 1
            out.append(c + ' ' * max(0, j - i - 1) + c)
            i = j + 1
            continue
        out.append(c)
        i += 1
    return ''.join(out), in_comment


def check_braces(path, lines):
    code, in_comment = [], False
    for line in lines:
        c, in_comment = code_of(line, in_comment)
        # In a macro, lines end in a backslash, which is not code; and one
        # ends with the "while (0)" of a do block, its ';' left to the user.
        c = c.rstrip().rstrip('\\')
        code.append(re.sub(r'\bwhile \(0\)\s*$', 'while (0);', c))

    problems = []
    for i, c in enumerate(code):
        # A preprocessor directive (#if, #else) has no body to check.
        directive = c.lstrip().startswith('#')

        # if / for / while: whatever follows the closing ')' of the condition
        # (which may be on a later line) must open a block. "while (...);"
        # ending a do-while is fine.
        for m in KEYWORD_PAREN.finditer('' if directive else c):
            depth, j, k, rest = 0, i, m.end() - 1, None
            while rest is None and j < len(code):
                line = code[j]
                while k < len(line):
                    if line[k] == '(':
                        depth += 1
                    elif line[k] == ')':
                        depth -= 1
                        if depth == 0:
                            rest = line[k + 1:].strip()
                            break
                    k += 1
                if rest is None:
                    j, k = j + 1, 0
            while rest == '' and j + 1 < len(code):     # body on a later line
                j += 1
                rest = code[j].strip()
            if rest is not None and not rest.startswith('{') and not rest.startswith(';'):
                problems.append((i + 1, "'%s' body must be a { } block" % m.group(1)))
        # else / do: must be followed by '{' (or by 'if' for else if).
        for m in KEYWORD_BARE.finditer('' if directive else c):
            rest = c[m.end():].strip()
            j = i
            while rest == '' and j + 1 < len(code):
                j += 1
                rest = code[j].strip()
            if not rest.startswith('{') and not (m.group(1) == 'else' and re.match(r'if\b', rest)):
                problems.append((i + 1, "'%s' body must be a { } block" % m.group(1)))
        # Rule 2: '{' belongs at the end of the line before it.
        if c.strip() == '{':
            problems.append((i + 1, "'{' must go at the end of the previous line, not on its own"))
    return ['%s:%d: %s' % (path, line, msg) for line, msg in problems]


ATTRIBUTE = re.compile(r'__attribute__\s*\(\(.*?\)\)')
PARAM_TAG = re.compile(r'@param\s+(\w+)')
BODY_START = re.compile(r'\)\s*\{')


def function_definitions(code):
    """Yields (first line, last line, signature text) for every function
    definition: a line at file level ending in '{' after a parameter list."""
    depth = 0
    for i, c in enumerate(code):
        s = c.strip()
        if (depth == 0 and BODY_START.search(s) and '=' not in s
                and not re.match(r'(#|typedef\b|struct\b|enum\b|union\b)', s)):
            j = i
            while j > 0:
                prev = code[j - 1].strip()
                if not prev or prev.endswith((';', '}', '{')) or prev.startswith('#'):
                    break
                j -= 1
            yield j, i, ' '.join(x.strip() for x in code[j:i + 1])
        depth += c.count('{') - c.count('}')


def parse_signature(sig):
    """Returns (is_void, parameter names) for a definition's signature."""
    sig = sig[:BODY_START.search(sig).end() - 1]
    close = sig.rindex(')')
    depth, open_ = 0, close
    while open_ >= 0:
        depth += {')': 1, '(': -1}.get(sig[open_], 0)
        if depth == 0:
            break
        open_ -= 1
    params_text = sig[open_ + 1:close]
    before = sig[:open_].rstrip()
    name = re.search(r'(\w+)$', before).group(1)
    prefix = ATTRIBUTE.sub(' ', before[:-len(name)])
    # Storage classes and all-capitals macros (KXT_CALL, ASM_CALL) say
    # nothing about the return type.
    words = [w for w in prefix.split()
             if w not in ('static', 'inline', 'extern') and not re.fullmatch(r'[A-Z][A-Z0-9_]*', w)]
    params, depth, part = [], 0, ''
    for ch in params_text + ',':
        if ch == ',' and depth == 0:
            part = re.sub(r'\[.*?\]', '', part).strip()
            if part and part not in ('void', '...'):
                m = re.search(r'(\w+)\s*\)?\s*(\(.*\))?$', part)
                params.append(m.group(1) if m else part)
            part = ''
            continue
        depth += {'(': 1, ')': -1}.get(ch, 0)
        part += ch
    return words == ['void'], params


def check_docblocks(path, lines):
    """Rule 3: every function definition has a /** ... */ docblock right
    above it, with a description, an @param per parameter and @return for
    a function that returns a value."""
    code, in_comment = [], False
    for line in lines:
        c, in_comment = code_of(line, in_comment)
        code.append(c)

    # What a macro defines is not a function yet.
    macro = False
    for i, line in enumerate(lines):
        if macro or line.lstrip().startswith('#'):
            code[i] = ''
            macro = line.rstrip().endswith(chr(92))

    problems = []
    for first, last, sig in function_definitions(code):
        is_void, params = parse_signature(sig)
        end = first - 1
        # A cppcheck suppression must sit right above the code it is for, so
        # it may come between the docblock and the function.
        while end >= 0 and lines[end].lstrip().startswith('// cppcheck-suppress'):
            end -= 1
        start = end
        while start >= 0 and not lines[start].lstrip().startswith('/*'):
            start -= 1
        if end < 0 or not lines[end].rstrip().endswith('*/') or start < 0 \
                or not lines[start].lstrip().startswith('/**'):
            problems.append((first + 1, 'function needs a /** ... */ docblock right above it'))
            continue
        block = '\n'.join(lines[start:end + 1])
        text = re.sub(r'/\*\*|\*/|^\s*\*', '', block, flags=re.M)
        if not text.split('@')[0].strip():
            problems.append((start + 1, 'docblock needs a description before its tags'))
        if re.search(r'^[ \t]*\*[ \t]*\n[ \t]*\*[ \t]*@', block, flags=re.M):
            problems.append((start + 1, 'docblock has an empty line before its tags'))
        documented = PARAM_TAG.findall(block)
        for p in params:
            if p not in documented:
                problems.append((start + 1, "docblock lacks '@param %s'" % p))
        for p in documented:
            if p not in params:
                problems.append((start + 1, "docblock has '@param %s', which is not a parameter" % p))
        if is_void and '@return' in block:
            problems.append((start + 1, "docblock has '@return', but the function returns nothing"))
        if not is_void and '@return' not in block:
            problems.append((start + 1, "docblock lacks '@return'"))
    return ['%s:%d: %s' % (path, line, msg) for line, msg in problems]


PARAGRAPH_MAX = 8
BRACES_ONLY = re.compile(r'^[{}();]*$')
LEAVES = re.compile(r'^(return\b.*;|continue;|break;)$')


def code_lines(lines):
    """Returns the code of each line, without comments, literals and macros."""
    code, in_comment, macro = [], False, False
    for line in lines:
        c, in_comment = code_of(line, in_comment)
        if macro or line.lstrip().startswith('#'):
            macro = line.rstrip().endswith(chr(92))
            c = ''
        code.append(c)
    return code


def body_of(code, last):
    """Returns the line numbers of a function body, from the line after the
    one that opens it to the one before the one that closes it."""
    depth, i = 0, last
    while i < len(code):
        depth += code[i].count('{') - code[i].count('}')
        if depth <= 0:
            break
        i += 1
    return range(last + 1, i)


def check_paragraphs(path, lines):
    """Rule 6: at most PARAGRAPH_MAX lines of code without a blank line."""
    code, problems = code_lines(lines), []
    for _, last, _ in function_definitions(code):
        run, table = 0, 0
        for i in body_of(code, last):
            c = code[i].strip()
            if not lines[i].strip():
                run = 0
                continue

            # An initializer is data: it counts as its first line.
            if table:
                table += c.count('{') - c.count('}')
                continue
            if re.search(r'=\s*\{', c) and c.count('{') > c.count('}'):
                table = c.count('{') - c.count('}')
            if not c or BRACES_ONLY.match(c.replace(' ', '')) or re.fullmatch(r'\}\s*else\s*\{', c):
                continue
            run += 1
            if run == PARAGRAPH_MAX + 1:
                problems.append((i + 1, 'more than %d lines of code without a blank line: split it into paragraphs' % PARAGRAPH_MAX))
    return ['%s:%d: %s' % (path, line, msg) for line, msg in problems]


def check_early_return(path, lines):
    """Rule 8: no else after a block that ends in return, continue or break."""
    code, problems, previous = code_lines(lines), [], ''
    for i, c in enumerate(code):
        c = c.strip()
        if not c:
            continue
        if re.match(r'\}\s*else\b', c) and LEAVES.match(previous):
            problems.append((i + 1, "no 'else' after a block that ends in '%s': return early" % previous.split()[0].rstrip(';')))
        previous = c
    return ['%s:%d: %s' % (path, line, msg) for line, msg in problems]


def block_end(code, start):
    """Returns the line that closes the block whose opening brace is on line
    start or on one of the lines after it, or None."""
    depth, opened = 0, False
    for i in range(start, len(code)):
        depth += code[i].count('{') - code[i].count('}')
        opened = opened or '{' in code[i]
        if opened and depth <= 0:
            return i
    return None


def check_loop_skips(path, lines):
    """Rule 8: a loop skips with continue rather than wrapping its whole body
    in an if."""
    code, problems = code_lines(lines), []
    for i, c in enumerate(code):
        if not re.match(r'\s*(for|while)\s*\(.*\{\s*$', c):
            continue
        end = block_end(code, i)
        body = [k for k in range(i + 1, end or i) if code[k].strip()]
        if not body or not re.match(r'\s*if\s*\(', code[body[0]]):
            continue

        # The if closes where the loop does, and has no else. One that ends by
        # leaving the loop, as a search does, is fine.
        if_end = block_end(code, body[0])
        inside = [code[k].strip() for k in body[1:-1]]
        leaves = inside and re.match(r'(return|break)\b', inside[-1])
        has_else = any(re.match(r'\}\s*else\b', code[k].strip()) for k in body[1:])
        if if_end is not None and if_end == body[-1] and code[if_end].strip() == '}' and not leaves and not has_else:
            problems.append((body[0] + 1, "the loop's whole body is an 'if': skip with 'continue' at the top instead"))
    return ['%s:%d: %s' % (path, line, msg) for line, msg in problems]


def main():
    roots = sys.argv[1:] or ['src']
    problems = []
    for root in roots:
        for directory, _, files in os.walk(root):
            for name in sorted(files):
                if name.endswith(('.c', '.h')):
                    path = os.path.join(directory, name)
                    with open(path, encoding='utf-8') as f:
                        lines = f.read().split('\n')
                    problems += check_braces(path, lines)
                    problems += check_docblocks(path, lines)
                    problems += check_paragraphs(path, lines)
                    problems += check_early_return(path, lines)
                    problems += check_loop_skips(path, lines)
    for p in problems:
        print(p)
    if problems:
        print('%d style problem(s), see CLAUDE.md' % len(problems))
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
