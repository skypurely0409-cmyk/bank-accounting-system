# Bank Account Management System

A console-based C++ coursework project demonstrating inheritance and runtime polymorphism. The interface and code comments are in Chinese.

## Design

- `Account`: abstract base class holding an account number and balance, with a virtual destructor and pure virtual withdrawal and account-type methods.
- `SavingAccount`: withdrawals cannot exceed the current balance.
- `CreditAccount`: withdrawals may use an overdraft allowance calculated from the balance immediately before each withdrawal.
- `Bank`: manages up to 1,000 accounts using `std::vector<std::unique_ptr<Account>>`. Account deletion and program exit automatically release account memory. Calls through base-class pointers dispatch to each derived account's implementation.

Supported operations: create, delete, balance enquiry, deposit, withdrawal, and account-type enquiry. Account numbers must be integers from `100000` through `999999`; duplicates are rejected. Deposits and withdrawals must be positive whole-number amounts that fit in a C++ `int`. Invalid, fractional, or overflowing input is rejected; end-of-input exits cleanly. Balances are displayed with two decimal places.

## Credit allowance

| Current positive balance | Allowance |
| --- | --- |
| Up to 10,000 | 5% of balance |
| Above 10,000, up to 100,000 | 7.5% of balance |
| Above 100,000, up to 200,000 | 10% of balance |
| Above 200,000 | 15% of balance |

The rate applies to the whole balance. Deposits immediately affect the next withdrawal's allowance. A zero or negative balance has zero allowance, so further withdrawals require a deposit restoring sufficient available funds. For example, depositing 1,000 into a new credit account permits a withdrawal of 1,050, leaving a balance of -50.

## Build and run

Requires a C++17 compiler. From the directory containing `main.cpp`:

```bash
g++ -std=c++17 -Wall -Wextra -Wpedantic main.cpp -o bank
./bank
```

On Windows, build as `bank.exe` and run `bank.exe`. Use a UTF-8 terminal for the Chinese interface.

## Scope

This is an educational, single-process simulation. Accounts exist only in memory and are lost on exit. Balances use `double`, as in the original coursework, and are not intended for production financial calculations. Deleting an account removes its balance or debt without settlement; no persistence, login, or real banking integration is included.
