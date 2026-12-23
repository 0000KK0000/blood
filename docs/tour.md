# A tour of Blood

This page teaches you enough Blood to write a small program with tests. You need to know another programming language, but it doesn't have to be a systems language.

You'll build one program, a piece at a time. After a trip with friends, it reads a file that says who paid how much, and works out who owes money and who gets some back:

```text
Ada gets back 65
Bo owes 25
Cam owes 40
```

## 1. Start a project

[Install Blood](../README.md#get-started), then make a project and run it:

```sh
blood new trip
cd trip
blood run
```

It prints `hello from trip`. The program is in `main.blood`. After the first line, `namespace trip`, there are two functions and a test:

```blood
pub fn greet() -> str {
    "hello from trip\n"
}

pub fn main() needs { std.sys.Stdio } fails { std.sys.IoError } {
    std.sys.Stdio.write_out(greet())?
}

test "greets" {
    assert greet() == "hello from trip\n"
}
```

- **`namespace trip`** names the code in this file, so other files can call `trip.greet()`. There are no imports. You write the full name instead, such as `std.sys.Stdio.write_out` from the standard library, `std`. Only names from your own namespace and a few common ones, such as `Vec`, are short.
- **`pub`** marks what other packages are meant to use.
- **`fn greet() -> str`** returns text. A function returns its last expression, so you don't need to write `return`.
- **`needs`, `fails` and `?`** show what else a function does. `main` uses the terminal (`std.sys.Stdio`), and writing there can fail (`std.sys.IoError`). Sections 3 and 6 explain them.
- **`test`** checks the code next to it.

You'll use these commands all the time:

| Command | What it does |
|---|---|
| `blood check` | Looks for mistakes without running anything |
| `blood test` | Runs the tests whose result could have changed |
| `blood run` | Builds the program and runs it |
| `blood show std.text.split_once` | Explains one function or type, from Blood or from your own program |

Now delete everything in `main.blood` except the first line. From here on, add each piece of code to the end of the file, and run `blood test` after each one.

## 2. Describe the data

```blood
/// One thing somebody paid for.
pub struct Expense {
    who: str
    amount: u64
}

/// What everything cost together.
pub fn total(expenses: [Expense]) -> u64 {
    let sum = 0
    for e in expenses { sum += e.amount }
    sum
}

test "total adds the amounts" {
    let expenses = [Expense { who: "Ada", amount: 120 }, Expense { who: "Bo", amount: 30 }]
    assert total(expenses) == 150
}
```

A `struct` groups values under one name. `str` is text, and `u64` is a whole number that can't be negative. `[Expense]` is a list of expenses that the function can read. A line with `///` describes the code below it, and `//` starts an ordinary comment.

`let` makes a variable, which you can change later. You rarely have to write its type, because Blood works it out from how you use it. If Blood can't tell, it asks you to add one.

Calculations are checked. If you subtract 2 from 1 in a `u64`, the program stops instead of continuing with a wrong number.

The last line that `blood test` prints should now include `passed=1`.

## 3. When something goes wrong

The file will have one expense on each line, such as `Ada,120`. People make typing mistakes, so reading a line can fail:

```blood
/// A line that isn't a name, a comma and a whole number.
@derive(Copy, Eq, Show)
pub struct BadLine { number: u64 }

pub fn parse_line(line: str, number: u64) -> Expense fails { BadLine } {
    try {
        let parts = line.split_once(",")?
        let amount = std.num.parse_u64(parts.after.trim())?
        Expense { who: parts.before.trim(), amount }
    } catch {
        _ => fail BadLine { number }
    }
}

/// Reads one expense from each line and skips empty lines.
pub fn parse(text: str) -> Vec<Expense> fails { BadLine } {
    let expenses = []
    let number = 0u64
    for line in text.split("\n") {
        number += 1
        if line.trim() != "" { expenses.push(parse_line(line, number)?) }
    }
    expenses
}

test "a bad line says which one" {
    let result = try parse("Ada,120\nBo\n")
    assert result is .Err(BadLine { number: 2 })
}
```

An error in Blood is an ordinary value. Here it's a struct with the line's number. After `fails`, a function lists every kind of error it can end with, and `fail` ends it with one.

When you call such a function, you choose what happens to its errors:

| You write | What happens |
|---|---|
| `parse_line(line, number)?` | The error goes on to your own caller, so your `fails` has to list it too. |
| `parse_line(line, number) ?? other` | You get the value `other` instead. |
| `try { ... } catch { ... }` | Each `?` inside `try` sends its error to `catch`, where you decide what to do. |
| `try parse_line(line, number)` | You get a `Result`: either `.Ok` with the value or `.Err` with the error. Put it in a `let` before `is` or `match` (Section 5). This works if there's only one kind of error. |

Two steps in `parse_line` can fail: `split_once` if there's no comma, and `parse_u64` if the amount isn't a number. For this program, both mean the same thing, so `catch` turns them into a `BadLine`. The `_` stands for any error.

You can't forget about an error by accident. Without the `?` in `parse`, `blood check` says:

```text
[check] rejected unhandled_failure: `trip.parse_line` raises `trip.BadLine`, which is not handled here ...
```

A few more things are new here:

- **`split_once(",")`** cuts the line at its first comma, into `parts.before` and `parts.after`. `trim` removes the spaces around a text.
- **`amount`** on its own, inside `Expense { ... }`, is short for `amount: amount`.
- **`Vec<Expense>`** is a list that can grow. `push` adds something at the end. You can use a `Vec` wherever a function takes a list like `[Expense]`.
- **`0u64`** says which kind of number this is. Blood usually sees that from the first place where you use a variable, but `number += 1` fits every kind.
- **`is`** compares a value with a pattern. This test passes if `result` is an error with the number 2.
- **`@derive(...)`** writes code for you. `Eq` lets you compare two values with `==`, and `Show` turns a value into text. Section 4 explains `Copy`.

## 4. Who owns a value

Blood has no garbage collector. Every value has one owner: a variable, or a larger value that contains it. Blood frees the value after its last use, and the compiler makes sure that nobody uses it after that. For this, it needs your help in three places: `.clone()`, `mut` and `move`.

Without `mut` or `move`, a parameter can only be read. Nothing is copied, and the value still belongs to the caller. Error messages call this a view:

```blood
/// How much each person paid.
pub fn paid_by(expenses: [Expense]) -> Map<str, u64> {
    let paid = Map.new()
    for e in expenses {
        let before = paid.lookup(e.who) ?? 0
        paid.insert(e.who.clone(), before + e.amount)
    }
    paid
}
```

`lookup` returns an `Option`: `.Some` with the value, or `.None` if the person isn't in the map yet. `??` works here too, and turns `.None` into 0.

The map has to keep each name, but the names belong to the list. So the map gets its own copy, `e.who.clone()`. If you leave out `.clone()`, the compiler stops you and suggests it:

```text
[check] rejected convention_mismatch: takes argument 2 by `move`, but this argument is `view`; the callee keeps this argument: write `move` on it, or `.clone()` it ...
```

The same goes for returning a name from a list that you only read. And if an error mentions `LenderKilled`, a `.clone()` where you keep the value usually solves it.

With `mut`, a function can change the caller's value. With `move`, it takes the value over:

```blood
/// Adds everything in `more` to the end of `expenses`.
pub fn add_all(mut expenses: Vec<Expense>, move more: Vec<Expense>) {
    expenses.append_move(move more)
}

test "add_all joins two lists" {
    let there = parse("Ada,120\n")?
    let back = parse("Bo,30\n")?
    add_all(mut there, move back)
    assert total(there) == 150
}
```

You write `mut` again in the call, so whoever reads it can see which value changes. Only the value before a dot doesn't need it, as in `expenses.push(e)`. For a value of your own, you can usually leave out `move`: `push` takes `e` over, too.

`append_move` moves everything from one list to the end of another. So after the call, `there` owns what was in `back`. If you use `back` again, the compiler shows you where it went:

```text
[access] rejected use_after_move: use of moved value `back` (moved at expr 11) — `.clone()` `back` before moving it ...
```

Numbers and `bool` are so small that Blood copies them, so you never have to think about who owns them. `@derive(Copy)` does the same for a small type of your own, such as `BadLine`.

This test also uses `?`, although it has no `fails`. In a test, an error that nobody catches makes the test fail.

## 5. Choose between cases

Everyone should pay the same share. If you compare that share with what a person paid, there are three possible results. An `enum` is a type that is always one of the cases you list, and a case can carry data:

```blood
/// What one person still has to do.
@derive(Copy, Eq, Show)
pub enum Balance {
    Owes { amount: u64 }
    GetsBack { amount: u64 }
    Settled
}

pub fn balance(paid: u64, share: u64) -> Balance {
    if paid < share {
        .Owes { amount: share - paid }
    } else if paid > share {
        .GetsBack { amount: paid - share }
    } else {
        .Settled
    }
}

pub fn Balance.describe(b: Balance, who: str) -> str {
    match b {
        .Owes { amount } => "$who owes $amount"
        .GetsBack { amount } => "$who gets back $amount"
        .Settled => "$who is settled up"
    }
}

test "who owes and who gets back" {
    assert balance(120, 50) == .GetsBack { amount: 70 }
    assert balance(30, 50).describe("Bo") == "Bo owes 20"
}
```

`.Owes` is short for `Balance.Owes`. You can leave out the type's name wherever Blood already knows it.

An `if` gives you a value too: the last line of the branch that runs. The same goes for `match`, `try` and `provide`. In a condition you can use `&&`, `||` and `!`.

`match` picks the first line that fits and takes the data out of the case. It has to cover all of them. If you add a fourth case to `Balance` later, the compiler points at every `match` that doesn't handle it yet.

A function with a type's name in front, such as `Balance.describe`, is a method. You call it with a dot, and the value before the dot becomes its first parameter. `push`, `trim` and `clone` are methods too.

Inside text, `$who` stands for the value of `who`. For anything longer than a name, use braces: `"${e.who}"`. Without them, only the name counts, so `"$who.len()"` prints `Ada.len()`.

## 6. Read the file, and test without one

Files, the network, the clock and the terminal are outside your program. In Blood, you reach them through **services**, and a function names the ones it uses after `needs`:

```blood
pub fn load(path: str) -> Vec<Expense> needs { std.sys.Fs } fails { std.sys.IoError, std.Malformed, BadLine } {
    parse(std.sys.Fs.read_text(path)?)?
}
```

`std.sys.Fs` is the file system. `read_text` can fail in two ways, so they're in `fails` too: the file can't be read (`IoError`), or it doesn't contain text (`Malformed`).

In a test, you can replace a service. `std.sys.MemFs` is a file system that only exists in memory, so this test needs no real file and leaves none behind:

```blood
test "load reads the file" {
    provide { std.sys.MemFs } {
        std.sys.write_text("trip.csv", "Ada,120\nBo,30\n")?
        assert total(load("trip.csv")?) == 150
    }
}
```

`provide` chooses what stands behind a service for the code in its braces. `load` stays the same, and you don't need a library for fake objects. `write_text` isn't part of the service. It's a function that uses it, like `load`, so its name has no `Fs`.

When you run the program, `main` gets the real file system. A test doesn't: without `provide`, this one wouldn't even compile, so a test can't touch your files by accident.

## 7. Let Blood find a mistake

If three people spent 150, each of them should pay 50. This first version has a mistake that's easy to miss:

```blood
/// Each person's share of `total`.
pub fn shares(total: u64, people: u64) -> Vec<u64> {
    [total / people for _ in 0..people]
}
```

The line in brackets builds a list. It has one element for each number from 0 up to `people`, not including `people` itself. The `_` is there because the function doesn't use that number.

You could test it with a few numbers you make up, but they may be numbers that work. Instead, write down what has to be true for all numbers, and let Blood choose them:

```blood
test "the shares add up to the total" (seed: u64, mut random: std.Tape) {
    let amount = random.pick(1000)
    let people = 1 + random.pick(9)
    let sum = 0
    for share in shares(amount, people) { sum += share }
    assert sum == amount
}
```

The part in parentheses makes this a test with random numbers. Blood runs it several times, each time with a different `seed`, and `random.pick(1000)` gives a number from 0 to 999. `blood test` now fails:

```text
fail cases=2 seed=1: assertion_failed: 464 != 465
original: bt1_35_trip.the shares add up to the total_1_465_7
reduced: bt1_35_trip.the shares add up to the total_1_1_1
rerun: blood test --replay 'bt1_35_trip.the shares add up to the total_1_465_7' --engine vm
```

The numbers at the end of `original` say what Blood tried: with seed 1, `random` gave 465 and then 7. That's 465 shared by 8 people. Dividing whole numbers drops the remainder, so everyone pays 58, and that only makes 464.

Blood then looks for a smaller case that fails too, which is easier to understand. Here, `reduced` is 1 shared by 2 people. The command after `rerun` tries the failing case again.

The remainder is `total % people`, and it's always smaller than the number of people. So the first few can pay 1 more. Replace `shares` with this, where `i` is the number that `_` skipped, and the test passes:

```blood
/// Each person's share of `total`. If it can't be divided evenly, the first ones pay 1 more.
pub fn shares(total: u64, people: u64) -> Vec<u64> {
    [if i < total % people { total / people + 1 } else { total / people } for i in 0..people]
}
```

## 8. Put it together

Two functions are still missing:

```blood
/// One line for each person, in alphabetical order.
pub fn report(expenses: [Expense]) -> str {
    let paid = paid_by(expenses)
    let names = paid.keys()
    names.sort()
    let each = shares(total(expenses), names.len())
    let out = ""
    for i in 0..names.len() {
        let who = names[i]
        let state = balance(paid.lookup(who) ?? 0, each[i])
        out.push("${state.describe(who)}\n")
    }
    out
}

test "the report is in alphabetical order" {
    assert report(parse("Bo,30\nAda,120\n")?) == "Ada gets back 45\nBo owes 45\n"
    assert report([]) == ""
}

pub fn main() -> u8 needs { std.sys.Env, std.sys.Fs, std.sys.Stdio } {
    let path = std.sys.Env.arg(0) ?? "trip.csv"
    try {
        let expenses = load(path)?
        std.sys.Stdio.write_out(report(expenses))?
        0
    } catch {
        BadLine { number } => {
            std.sys.Stdio.eprintln("$path, line $number: expected a name, a comma and a whole number")
            1
        }
        std.Malformed { .. } => {
            std.sys.Stdio.eprintln("$path isn't a text file")
            1
        }
        e => {
            std.sys.Stdio.eprintln("$e")
            1
        }
    }
}
```

In `report`, `keys` returns a new list with the names, and `out.push(...)` adds to the end of a text.

`main` now reads the file's name from the command line: `std.sys.Env.arg(0)` is the first word after the program's own name. If there isn't one, it uses `trip.csv`. The number it returns is the exit code, which is 0 if everything went well.

Each kind of error gets its own message. `{ .. }` skips what's inside an error, and the last case, `e`, gets whatever is left, which is the `IoError`. `eprintln` writes to the error output, so a message never ends up in the report.

Next to `main.blood`, create a file called `trip.csv`:

```text
Ada,120
Bo,30
Cam,15
```

`blood run` now prints the result from the top of this page. Change the second line to `Bo thirty`, and it prints `trip.csv, line 2: expected a name, a comma and a whole number`. For another file, write its name after `--`. If you run `blood run -- summer.csv` and there's no such file, you get `summer.csv: No such file or directory`.

When you're happy with the program, `blood build --release` makes a fast version of it: a single file called `trip` that you can start with `./trip`.

## 9. Do two things at once

Say the costs are in two files, one for the way there and one for the way back. `all` can run its parts at the same time, and gives you their results in order:

```blood
pub fn load_both() -> Vec<Expense> needs { std.sys.Fs, std.tasks.Tasks } fails { std.sys.IoError, std.Malformed, BadLine } {
    let (there, back) = all { load("there.csv")?, load("back.csv")? }
    add_all(mut there, move back)
    there
}
```

`let (there, back)` puts each result in its own variable. If one part fails, `all` asks the others to stop, waits until they have, and fails as well. So nothing keeps running in the background.

Running tasks is a service too, but this one you always choose yourself, even in `main`. There, you leave it out of `needs` and write `provide { std.tasks.PoolTasks } { load_both()? }`, which uses several threads.

Programs that do several things at once are hard to test, because the order can change from run to run. With `std.tasks.Tasks.Deterministic`, a test runs its tasks in the same order every time:

```blood
test "load_both reads both files" {
    provide { std.sys.MemFs, std.tasks.Tasks.Deterministic } {
        std.sys.write_text("there.csv", "Ada,120\n")?
        std.sys.write_text("back.csv", "Bo,30\n")?
        assert total(load_both()?) == 150
    }
}
```

## Where to go next

The whole program is in [`guide/tour.blood`](guide/tour.blood). If you'd like to practise, change it a little:

- Name the person who paid the most, on a line below the list.
- Allow a comment after the amount, such as `Ada,120,hotel`.
- Refuse a line without a name. At the moment, `,40` counts as somebody.
- Write the report to a file as well, in a function that you test with `MemFs`.

This tour left out a lot, such as traits, generics and closures.

| You want to | Go to |
|---|---|
| See what a type can do | `blood map --sig 'std.Map.*'` lists every function for a `Map` |
| Look something up in the language | [`blood guide language`](guide/language.md) and the [other cards](guide/README.md), which are short and dense |
| Write an HTTP client or server | [`pkg/http`](../pkg/http/README.md) |
| Use a database | [`pkg/sql`](../pkg/sql/README.md) |
| Build a terminal app or a desktop app | [`pkg/tui`](../pkg/tui/README.md) or [`pkg/ui`](../pkg/ui/README.md) |
| Call a C library | [`examples/c-library`](../examples/c-library/README.md) |
| Add a package to your project | [`blood guide packages`](guide/packages.md) |

If something here didn't work or didn't make sense, please [open an issue](https://github.com/anomalyco/blood/issues).
